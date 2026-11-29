#include "engine/evaluate.hpp"
#include "scoresystems/bonuspoints.hpp"
#include "scoresystems/piecevalues.hpp"
#include "scoresystems/pst.hpp"

#include <algorithm>
#include <limits>

namespace engine {

    namespace {
        // Squares strictly between a and b, `step` apart (8 for same file, 1
        // for same rank). Used to check nothing blocks the line between two
        // rooks before calling them "connected".
        chess::Bitboard between(int a, int b, int step) {
            chess::Bitboard mask;
            for (int sq = std::min(a, b) + step; sq < std::max(a, b); sq += step) {
                mask |= chess::Bitboard::fromSquare(sq);
            }
            return mask;
        }

        // Every square a single piece of this type/color attacks from `sq`,
        // given the board's full occupancy (needed for sliders). Used to
        // build up "every square this side attacks" for the space-control
        // bonus, reusing the square each piece already gets popped to in
        // the main material/PST loop below.
        chess::Bitboard pieceAttacks(int pieceType, chess::Color color, int sq, chess::Bitboard occ) {
            chess::Square square(sq);
            switch (pieceType) {
            case 0: return chess::attacks::pawn(color, square);
            case 1: return chess::attacks::knight(square);
            case 2: return chess::attacks::bishop(square, occ);
            case 3: return chess::attacks::rook(square, occ);
            case 4: return chess::attacks::queen(square, occ);
            case 5: return chess::attacks::king(square);
            default: return chess::Bitboard{};
            }
        }
    } // namespace

    int evaluate(const chess::Board& board, EvalBreakdown* breakdown)
    {
        chess::Color engineSide = board.sideToMove();

        int material = 0;
        int positional = 0;
        int bonus = 0;

        // Game phase: 1.0 with (close to) the full set of minors/majors still
        // on the board, fading toward 0.0 as material comes off. Standard
        // phase weights; pawns and kings don't count. Used to taper the
        // king's PST between "hide on the back rank" and "get active and
        // centralize" as the game empties out.
        int phaseMaterial = 0;
        for (chess::Color c : {chess::Color::WHITE, chess::Color::BLACK}) {
            phaseMaterial += board.pieces(chess::PieceType::KNIGHT, c).count() * 1;
            phaseMaterial += board.pieces(chess::PieceType::BISHOP, c).count() * 1;
            phaseMaterial += board.pieces(chess::PieceType::ROOK, c).count() * 2;
            phaseMaterial += board.pieces(chess::PieceType::QUEEN, c).count() * 4;
        }
        constexpr int kMaxPhaseMaterial = 24; // 2 * (2*1 + 2*1 + 2*2 + 1*4)
        const float phase = std::min(1.0f, static_cast<float>(phaseMaterial) / kMaxPhaseMaterial);

        // Non-king material per side (WHITE, BLACK) — feeds the mop-up
        // mating heuristic below, which needs to know who's overwhelmingly
        // ahead and who has almost nothing left to defend with.
        int sideMaterial[2] = { 0, 0 };

        // Every square each side attacks, at all — built up as each piece
        // is visited below. Feeds the safe-space-control bonus after the
        // loop (needs both sides' attacks to know what's actually
        // contested, not just what one side can reach).
        chess::Bitboard attacksByColor[2];
        const chess::Bitboard occAll = board.occ();

        for (chess::Color color : {chess::Color::WHITE, chess::Color::BLACK}) {
            int sign = (color == engineSide) ? 1 : -1;

            for (int pt = 0; pt < 6; ++pt) {
                chess::PieceType type = static_cast<chess::PieceType::underlying>(pt);
                chess::Bitboard bb = board.pieces(type, color);

                const std::array<int, 64>* table = nullptr;
                switch (pt) {
                case 0: table = &engine::pst::PawnTable;   break;
                case 1: table = &engine::pst::KnightTable; break;
                case 2: table = &engine::pst::BishopTable; break;
                case 3: table = &engine::pst::RookTable;   break;
                case 4: table = &engine::pst::QueenTable;  break;
                case 5: table = &engine::pst::KingTable;   break;
                }

                sideMaterial[static_cast<int>(color)] +=
                    engine::piecevalues::PieceValue[type] * bb.count();

                while (bb) {
                    int sq = bb.pop();
                    int idx = color == chess::Color::WHITE ? sq : sq ^ 56;
                    material += sign * engine::piecevalues::PieceValue[type];
                    attacksByColor[static_cast<int>(color)] |= pieceAttacks(pt, color, sq, occAll);

                    if (pt == 5) {
                        // King: taper between the middlegame table (hide on
                        // the back rank/corners) and the endgame one
                        // (centralize), instead of a single flat lookup.
                        float mg = static_cast<float>(engine::pst::KingTable[idx]);
                        float eg = static_cast<float>(engine::pst::EndgameKingTable[idx]);
                        positional += sign * static_cast<int>(mg * phase + eg * (1.0f - phase));
                    } else {
                        positional += sign * (*table)[idx];
                    }
                }
            }

            // Everything below depends only on `color`, not on `pt` — it ran
            // once per piece type (6x too much) when it lived inside the loop
            // above. Keep new per-color bonus terms down here, not up there.

            // preserve castling rights
            if (board.castlingRights().has(color) || hasCastled(board, color))
            {
                bonus += sign * bonuspoints::CASTLING_RIGHTS;
            }

            chess::Bitboard pawns = board.pieces(chess::PieceType::PAWN, color);

            for (int f = 0; f < 8; ++f) {
                chess::Bitboard fileMask(static_cast<chess::File::underlying>(f)); // all 8 squares of that file
                int pawnsOnFile = (pawns & fileMask).count();
                if (pawnsOnFile == 0) continue;

                if (pawnsOnFile > 1) {
                    bonus += sign * bonuspoints::DOUBLE_PAWNS * (pawnsOnFile - 1);
                }

                chess::Bitboard neighborMask; // empty by default
                if (f > 0) neighborMask |= chess::Bitboard(static_cast<chess::File::underlying>(f - 1));
                if (f < 7) neighborMask |= chess::Bitboard(static_cast<chess::File::underlying>(f + 1));

                bool isolated = (pawns & neighborMask).empty(); // no friendly pawns on either side

                if (isolated) {
                    bonus += sign * bonuspoints::ISOLATED_PAWN * pawnsOnFile;
                }
            }

            // Pawn storm: once this side has actually castled, pushing the
            // pawns in front of its own king only opens it up — but pawns
            // on the OTHER wing are safe to push, since that's not where
            // the king lives. Advancing them gains space and can open
            // lines against the enemy king without touching your own
            // shield. Gated on having castled so this doesn't reward
            // random pawn pushes before the king has committed to a side.
            if (hasCastled(board, color)) {
                const int kingFile = board.kingSq(color).index() % 8;
                const bool kingOnKingside = kingFile >= 4;

                chess::Bitboard stormPawns = pawns;
                while (stormPawns) {
                    int sq = stormPawns.pop();
                    const int file = sq % 8;
                    if ((file >= 4) == kingOnKingside) continue; // same side as the king: that's the shield, skip it

                    const int rank = sq / 8;
                    const int advancement = color == chess::Color::WHITE ? rank - 1 : 6 - rank;
                    if (advancement > 0) {
                        bonus += sign * bonuspoints::PAWN_STORM_PER_RANK * advancement;
                    }
                }
            }

            // King safety: a hole in the pawn shield on the king's own file
            // or either neighbor lets the opponent's rooks/queen straight at
            // it, regardless of whether this side ever actually castled —
            // the danger is about the king's current square, not its
            // history. (A king that castled queenside and then had to run
            // from b1 to a1 as its shield got stripped is exactly the
            // pattern this is meant to catch; hasCastled() alone would have
            // stopped applying the moment it stepped off c1/g1/c8/g8.)
            // Scaled by phase: this is a middlegame danger (queens and
            // rooks still on the board), not an endgame one.
            {
                const int kingFile = board.kingSq(color).index() % 8;
                const int lo = std::max(0, kingFile - 1);
                const int hi = std::min(7, kingFile + 1);
                const chess::Bitboard enemyPawns = board.pieces(chess::PieceType::PAWN, ~color);

                int shieldPenalty = 0;
                for (int f = lo; f <= hi; ++f) {
                    chess::Bitboard fileMask(static_cast<chess::File::underlying>(f));
                    if (!(pawns & fileMask).empty()) continue; // shield pawn present on this file

                    shieldPenalty += bonuspoints::KING_SHIELD_MISSING;
                    if ((enemyPawns & fileMask).empty()) {
                        shieldPenalty += bonuspoints::KING_OPEN_FILE;
                    }
                }
                bonus += sign * static_cast<int>(shieldPenalty * phase);
            }

            chess::Bitboard rooks = board.pieces(chess::PieceType::ROOK, color);

            for (int f = 0; f < 8; ++f) {
                chess::Bitboard fileMask(static_cast<chess::File::underlying>(f)); // all 8 squares of that file
                chess::Bitboard onFile = rooks & fileMask;
                int rooksOnFile = onFile.count();

                if (rooksOnFile > 1) {
                    chess::Bitboard gap = between(onFile.lsb(), onFile.msb(), 8);
                    if ((board.occ() & gap).empty()) { // nothing (friend or foe) blocking the file between them
                        bonus += sign * bonuspoints::CONNECTED_ROOKS * (rooksOnFile - 1);
                    }
                }
            }

            for (int l = 0; l < 8; ++l) {
                chess::Bitboard rankMask(static_cast<chess::Rank::underlying>(l)); // all 8 squares of that rank
                chess::Bitboard onRank = rooks & rankMask;
                int rooksOnRank = onRank.count();

                if (rooksOnRank > 1) {
                    chess::Bitboard gap = between(onRank.lsb(), onRank.msb(), 1);
                    if ((board.occ() & gap).empty()) { // nothing blocking the rank between them
                        bonus += sign * bonuspoints::CONNECTED_ROOKS * (rooksOnRank - 1);
                    }
                }
            }
        }

        // Safe space control + safe threats on higher-value pieces.
        for (chess::Color color : {chess::Color::WHITE, chess::Color::BLACK}) {
            const int sign = (color == engineSide) ? 1 : -1;
            const chess::Color opponent = ~color;

            // Space: squares in the opponent's half that we attack and they
            // don't contest back at all — real influence over enemy
            // territory, without needing to occupy it or risk anything.
            constexpr std::uint64_t kRanks5to8 = 0xFFFFFFFF00000000ULL;
            const chess::Bitboard enemyHalf = color == chess::Color::WHITE
                                                   ? chess::Bitboard(kRanks5to8)
                                                   : chess::Bitboard(~kRanks5to8);
            const chess::Bitboard safeSpace = attacksByColor[static_cast<int>(color)] & enemyHalf &
                                               ~attacksByColor[static_cast<int>(opponent)];
            bonus += sign * bonuspoints::SPACE_CONTROL * safeSpace.count();

            // Threats: an enemy piece worth more than the cheapest of our
            // pieces attacking it, where they don't have at least as many
            // defenders on that square as we have attackers — a simplified
            // stand-in for a full exchange evaluation, not a complete one,
            // but enough to reward setting up a threat that would actually
            // stick rather than just touching something defended.
            chess::Bitboard enemyPieces = board.us(opponent) & ~board.pieces(chess::PieceType::KING, opponent);
            while (enemyPieces) {
                const int sq = enemyPieces.pop();
                const chess::Square square(sq);
                const chess::PieceType enemyType = board.at<chess::PieceType>(square);
                const int enemyValue = piecevalues::PieceValue[enemyType];

                // Cheap reject first: attackers() recomputes every attacker
                // direction (pawns, knight, sliders, king) from scratch, so
                // it's worth skipping entirely for the common case of a
                // piece nothing of ours even touches — attacksByColor[color]
                // already has that answer as a single bit test, built for
                // free while visiting every piece above.
                if (!attacksByColor[static_cast<int>(color)].check(sq)) continue;

                const chess::Bitboard myAttackers = chess::attacks::attackers(board, color, square);
                if (myAttackers.empty()) continue;

                int cheapestAttackerValue = std::numeric_limits<int>::max();
                chess::Bitboard tmp = myAttackers;
                while (tmp) {
                    const int attackerSq = tmp.pop();
                    const int attackerValue =
                        piecevalues::PieceValue[board.at<chess::PieceType>(chess::Square(attackerSq))];
                    cheapestAttackerValue = std::min(cheapestAttackerValue, attackerValue);
                }

                if (cheapestAttackerValue >= enemyValue) continue; // not a "lower piece threatens higher" case

                // Same shortcut for the defender side: no point calling
                // attackers() again just to learn there are zero of them.
                const chess::Bitboard theirDefenders = attacksByColor[static_cast<int>(opponent)].check(sq)
                                                            ? chess::attacks::attackers(board, opponent, square)
                                                            : chess::Bitboard{};
                if (static_cast<int>(theirDefenders.count()) > myAttackers.count()) continue; // too well defended

                const int valueDiff = enemyValue - cheapestAttackerValue;
                bonus += sign * bonuspoints::SAFE_THREAT_PER_PAWN * (valueDiff / 100);
            }
        }

        // Basic mating technique ("mop-up"): once one side has almost
        // nothing left to defend with and the other has enough material to
        // actually force mate, reward pushing the weak king toward the
        // edge/corner and bringing the strong side's own king closer to
        // help — the two ideas behind every basic king+queen/rook-vs-king
        // mate. Gated tightly so it never kicks in during normal,
        // roughly-even play.
        {
            const chess::Color weakSide =
                sideMaterial[0] < sideMaterial[1] ? chess::Color::WHITE : chess::Color::BLACK;
            const chess::Color strongSide = ~weakSide;
            const int advantage = sideMaterial[static_cast<int>(strongSide)] -
                                   sideMaterial[static_cast<int>(weakSide)];

            if (sideMaterial[static_cast<int>(weakSide)] <= piecevalues::PieceValue[static_cast<int>(chess::PieceType::BISHOP)] &&
                advantage >= piecevalues::PieceValue[static_cast<int>(chess::PieceType::ROOK)]) {

                const int sign = (strongSide == engineSide) ? 1 : -1;

                const chess::Square strongKing = board.kingSq(strongSide);
                const chess::Square weakKing = board.kingSq(weakSide);

                const int wf = weakKing.index() % 8, wr = weakKing.index() / 8;
                const int sf = strongKing.index() % 8, sr = strongKing.index() / 8;

                // 0 at the center, growing toward the rim/corners — the
                // "drive the king to the edge" half of the technique.
                const int centerDistance = std::max(std::abs(wf - 3), std::abs(wf - 4)) +
                                            std::max(std::abs(wr - 3), std::abs(wr - 4));

                // Chebyshev distance between the two kings — the strong
                // side's king has to come help, it can't mate alone.
                const int kingDistance = std::max(std::abs(sf - wf), std::abs(sr - wr));

                bonus += sign * (centerDistance * 10 - kingDistance * 4);
            }
        }

        int mobility{ 0 };

        //chess::Movelist myMoves;
        //chess::movegen::legalmoves(myMoves, workingBoard);
        //
        //workingBoard.makeNullMove();
        //
        //chess::Movelist theirMoves;
        //chess::movegen::legalmoves(theirMoves, workingBoard);
        //workingBoard.unmakeNullMove();
        //
        //mobility = int(float(static_cast<int>(myMoves.size()) - static_cast<int>(theirMoves.size())) * 0.5f );

        if (breakdown) {
            breakdown->material = material;
            breakdown->mobility = mobility;
        }

        return material + mobility  + positional + bonus;
    }

    bool hasCastled(const chess::Board& board, chess::Color color) {
        chess::Square kingSq = board.kingSq(color);
        chess::Square kingside = color == chess::Color::WHITE ? chess::Square("g1") : chess::Square("g8");
        chess::Square queenside = color == chess::Color::WHITE ? chess::Square("c1") : chess::Square("c8");
        return kingSq == kingside || kingSq == queenside;
    }

} // namespace engine
