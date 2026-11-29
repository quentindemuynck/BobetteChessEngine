#include "engine/search.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <limits>
#include <mutex>
#include <random>
#include <thread>
#include <utility>
#include <vector>

#include "engine/evaluate.hpp"
#include "engine/openingbook.hpp"
#include "scoresystems/piecevalues.hpp"

namespace engine {

namespace {

// MVV-LVA (most valuable victim, least valuable attacker): captures sort
// before quiet moves, and among captures, taking a big piece with a small
// one sorts before taking a big piece with another big one. This is what
// lets alpha-beta actually cut off branches early instead of only pruning
// whatever the move generator happened to list last. Promotions get the
// same "forcing move" treatment as captures (scored by the value of the
// piece gained, plus whatever's captured along the way) — queening is just
// as urgent as winning material.
int moveOrderScore(const chess::Board& board, chess::Move move) {
    if (move.typeOf() == chess::Move::PROMOTION) {
        int score = piecevalues::PieceValue[move.promotionType()] * 10;
        if (board.isCapture(move)) {
            score += piecevalues::PieceValue[board.getCapturing<chess::PieceType>(move)] * 10;
        }
        return score + 1; // never 0: a promotion is always "forcing", never a plain quiet move
    }
    if (!board.isCapture(move)) return 0;
    int victim = piecevalues::PieceValue[board.getCapturing<chess::PieceType>(move)];
    int attacker = piecevalues::PieceValue[board.at<chess::PieceType>(move.from())];
    return victim * 10 - attacker;
}

// Each OS thread picks its own seed once, the first time it calls this, and
// keeps it for its whole search. Fixed per thread is the important part:
// it's what lets a thread's own search stay internally consistent across
// its many repeat visits to the same position (an ordering that changes
// every time you look at the same node undermines the cutoffs alpha-beta
// depends on), while still differing from every other thread's seed.
std::uint64_t threadSeed() {
    thread_local const std::uint64_t seed = std::random_device{}();
    return seed;
}

// Deterministic, cheap mix of (this thread's seed, the position, the move)
// into a small int — unpredictable-looking, not actually random: the same
// thread asking about the same move in the same position always gets the
// same answer, but different threads get different answers. That's what
// makes parallel search threads diverge deep into the tree instead of
// retracing each other in near-lockstep, without sacrificing any one
// thread's own search stability to do it.
int orderJitter(std::uint64_t positionHash, chess::Move move) {
    std::uint64_t x = positionHash ^ threadSeed() ^
                       (static_cast<std::uint64_t>(move.move()) * 0x9E3779B97F4A7C15ULL);
    x ^= x >> 33;
    x *= 0xFF51AFD7ED558CCDULL;
    x ^= x >> 33;
    return static_cast<int>(x % 8);
}

// Ply-indexed "killer" moves and a [color][from][to] history table, both
// thread-local (each Lazy SMP thread keeps its own — a fresh OS thread
// starts with these zero-initialized, so nothing leaks between unrelated
// findBestMove calls, and they naturally reset every new search). Neither
// is ever used for correctness, only move ordering: a quiet move that
// caused a beta cutoff before is tried early next time the same situation
// comes up, which is what lets alpha-beta actually find those cutoffs
// again quickly instead of re-discovering them move-by-move every time.
constexpr int kMaxPly = 128;
thread_local chess::Move g_killers[kMaxPly][2];
thread_local int g_history[2][64][64];

// Null-move pruning is unsound ("zugzwang") for a side with nothing but
// pawns and a king left — those are exactly the endgames where doing
// nothing can genuinely be your worst option, not a sign the position is
// safe. Gate null-move on having at least one piece that isn't a pawn.
bool hasNonPawnMaterial(const chess::Board& board, chess::Color color) {
    return !(board.pieces(chess::PieceType::KNIGHT, color) |
             board.pieces(chess::PieceType::BISHOP, color) |
             board.pieces(chess::PieceType::ROOK, color) |
             board.pieces(chess::PieceType::QUEEN, color))
                .empty();
}

// Shared depth ceiling for every "this is too shallow a subtree to bother
// with" static-pruning technique below (reverse futility, futility,
// late-move pruning). Past this depth the margins/thresholds would have to
// grow implausibly large to stay sound, at which point there's nothing left
// to prune anyway — deep subtrees get cut down by null-move pruning and LMR
// instead.
constexpr int kMaxStaticPruneDepth = 8;

// Reverse futility pruning margin, per ply of remaining depth: how far
// above beta the static eval has to sit before "this node fails high
// regardless of which move gets played" is trusted without searching any
// move at all.
constexpr int kRfpMarginPerDepth = 85;

// Futility pruning margins, indexed by depth (index 0 unused — depth is
// always >= 1 here, depth 0 already dispatched to quiescence earlier).
// How much a quiet move's score could plausibly swing by, by the time
// `depth` more plies have been searched — if even that optimistic a swing
// can't reach alpha, the move isn't worth a full search just to confirm it.
constexpr int kFutilityMargins[kMaxStaticPruneDepth + 1] = {
    0, 100, 160, 220, 280, 340, 400, 460, 520,
};

// Late-move pruning: at shallow depth, once this many quiet moves have
// already been tried this ply without raising alpha, the move ordering
// (captures/promotions/killers/history first) makes it vanishingly likely
// any further quiet move is the exception — skip the rest outright, no
// search at all, not even a reduced one.
int lateMoveThreshold(int depth) {
    return 4 + depth * depth;
}

// Aspiration windows: once an iteration has a trustworthy prior score to
// center on (depth >= this), start each root move's search with a narrow
// window around it instead of the full -inf/+inf range, widening and
// re-searching only on the rare move whose true score actually falls
// outside that window. Shallower than this, there's no prior score worth
// trusting yet, so the full window is used as before.
constexpr int kAspirationMinDepth = 4;
constexpr int kAspirationInitialDelta = 25;

void orderMoves(const chess::Board& board, chess::Movelist& moves, int ply,
                 chess::Move preferred = chess::Move::NO_MOVE) {
    const int n = moves.size();
    const std::uint64_t hash = board.hash();
    const chess::Color us = board.sideToMove();
    const bool haveKillers = ply >= 0 && ply < kMaxPly;
    const chess::Move killer0 = haveKillers ? g_killers[ply][0] : chess::Move::NO_MOVE;
    const chess::Move killer1 = haveKillers ? g_killers[ply][1] : chess::Move::NO_MOVE;

    // Tiers, highest first: the TT's remembered best move, then every
    // capture/promotion ordered by MVV-LVA, then killer moves, then every
    // other quiet move ordered by history score (with jitter breaking ties
    // among moves history hasn't seen yet). Each tier's range is kept well
    // clear of the one below it, so e.g. a bad capture never loses out to
    // a quiet move with a big history score.
    constexpr int kCaptureTier = 1'000'000;
    constexpr int kKillerTier = 500'000;

    std::array<std::pair<int, chess::Move>, chess::constants::MAX_MOVES> scored{};
    for (int i = 0; i < n; ++i) {
        chess::Move m = moves[i];
        int s;
        if (m == preferred) {
            s = std::numeric_limits<int>::max();
        } else {
            const int base = moveOrderScore(board, m);
            if (base != 0) {
                s = kCaptureTier + base;
            } else if (haveKillers && m == killer0) {
                s = kKillerTier + 1;
            } else if (haveKillers && m == killer1) {
                s = kKillerTier;
            } else {
                s = g_history[static_cast<int>(us)][m.from().index()][m.to().index()] * 8 +
                    orderJitter(hash, m);
            }
        }
        scored[i] = { s, m };
    }

    std::sort(scored.begin(), scored.begin() + n,
               [](const std::pair<int, chess::Move>& a, const std::pair<int, chess::Move>& b) {
                   return a.first > b.first;
               });

    for (int i = 0; i < n; ++i) moves[i] = scored[i].second;
}

// --- Transposition table ---------------------------------------------------
// Caches, per position (by Zobrist hash), the last depth it was searched to,
// the score found, whether that score is exact or just a bound (alpha-beta
// cutoffs only ever prove a bound, not the exact value), and the move that
// was best. Reused both to skip re-searching a position outright and to try
// its remembered best move first elsewhere, which is what makes alpha-beta
// cutoffs actually fire early.
//
// Shared by every search thread (that's the point — see findBestMove), so
// every access is guarded by a lock. Striped across many mutexes rather than
// one global lock, so threads working on different parts of the tree mostly
// don't contend with each other. Each access only ever copies a whole entry
// in or out while holding its stripe's lock — the lock is never held across
// a recursive search call.

enum class Bound : std::uint8_t { EXACT, LOWER, UPPER };

struct TTEntry {
    std::uint64_t hash = 0;
    int depth = -1;
    int score = 0;
    Bound bound = Bound::EXACT;
    chess::Move bestMove = chess::Move::NO_MOVE;
};

// 8M entries (~200MB) rather than the 1M this was before multithreading:
// with 8 threads each covering different parts of the tree (that's the
// whole point of the per-thread move-order jitter above), the table fills
// with far more distinct positions per second than one thread ever
// produced alone. Measured directly: at the smaller size, threads were
// evicting each other's still-useful entries fast enough that going deeper
// got *slower*, not faster, with wild run-to-run variance; at this size,
// deeper searches sped up by roughly 4-10x and became consistent.
constexpr std::size_t kTTSize = 1 << 23;
constexpr std::size_t kTTLocks = 4096;   // stripes; a power of two divides kTTSize evenly

std::vector<TTEntry> g_tt(kTTSize);
std::array<std::mutex, kTTLocks> g_ttLocks;

// Total negamax/quiescence calls across every search thread, since the last
// reset in findBestMove. Relaxed is enough: this only ever feeds a "nodes"/
// "nps" figure for UCI `info` lines and chat stats, never a correctness
// decision, so losing a few increments to a race isn't a real problem.
std::atomic<std::uint64_t> g_nodes{0};

// steady_clock's own duration period is finer than milliseconds (nanoseconds
// or similar on every platform this targets), so comparing it directly
// against a `budget` of milliseconds::max() — what allocateTime() returns
// for a depth-only or "infinite" search with no clock info at all — forces
// an implicit conversion of that sentinel into the finer unit, which
// overflows: budget ends up promoted to a wildly wrong, often negative
// value, and every time check below would then see "time's up" before the
// search even starts. Casting the elapsed time down to milliseconds first
// avoids ever needing to represent milliseconds::max() in a finer unit.
bool timeUp(std::chrono::steady_clock::time_point start, std::chrono::milliseconds budget) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - start) >= budget;
}

TTEntry probeTT(std::uint64_t hash) {
    const std::size_t idx = hash % kTTSize;
    std::lock_guard<std::mutex> lock(g_ttLocks[idx % kTTLocks]);
    return g_tt[idx];
}

void storeTT(std::uint64_t hash, int depth, int score, Bound bound, chess::Move bestMove) {
    const std::size_t idx = hash % kTTSize;
    std::lock_guard<std::mutex> lock(g_ttLocks[idx % kTTLocks]);
    TTEntry& e = g_tt[idx];
    e.hash = hash;
    e.depth = depth;
    e.score = score;
    e.bound = bound;
    e.bestMove = bestMove;
}

// Mate scores (kMateScore - ply) are specific to how deep *this* node is in
// *this* search, so a cached one can't be reused as-is from a different ply
// without adjusting it — easy to get subtly wrong. Simplest safe choice:
// never use a cached mate score for a cutoff, only ever for move ordering.
bool isMateScore(int score) {
    return score > kMateScore - 10000 || score < -(kMateScore - 10000);
}

// Per-thread outcome of one full iterative-deepening run from the root.
struct ThreadResult {
    chess::Move bestMove = chess::Move::NO_MOVE;
    int depthReached = 0;
};

// One thread's complete search from the root: same iterative-deepening loop
// `findBestMove` used to run directly, just on this thread's own board copy
// and writing into `result` instead of returning. All threads share the
// transposition table above, which is how they actually help each other —
// one thread's finished nodes become another thread's cache hits.
//
// Without `threadIndex` doing anything, every thread would run the exact
// same deterministic search in near-lockstep — same move order, same
// everything — and mostly just duplicate each other's work instead of
// covering more ground. Rotating the root move order per thread gives each
// one a different first move (and therefore a different initial alpha
// bound and a genuinely different early search), while every thread still
// evaluates every root move each depth, so correctness is unaffected.
void searchWorker(chess::Board board, chess::Movelist rootMoves, int maxDepth, int threadIndex,
                   std::chrono::steady_clock::time_point start, std::chrono::milliseconds budget,
                   ThreadResult& result, std::vector<MoveEval>* debugOut, DepthCallback onDepth) {
    orderMoves(board, rootMoves, 0);
    if (rootMoves.size() > 1) {
        const std::size_t shift = static_cast<std::size_t>(threadIndex) % rootMoves.size();
        std::rotate(rootMoves.begin(), rootMoves.begin() + shift, rootMoves.end());
    }

    chess::Move bestMove = rootMoves.front();
    int depthReached = 0;
    const bool wantPv = debugOut != nullptr || static_cast<bool>(onDepth);

    // Centers each depth's aspiration window (see below) on the previous
    // depth's result. 0 is a reasonable "no information yet" default — the
    // shallow depths that would actually see it don't use the window
    // anyway (see kAspirationMinDepth).
    int prevScore = 0;

    for (int depth = 1; depth <= maxDepth; ++depth) {
        chess::Move bestMoveThisDepth = rootMoves.front();
        int bestScoreThisDepth{ -kInfinity };
        std::vector<chess::Move> bestPvThisDepth;
        std::vector<MoveEval> evalsThisDepth;
        bool completed = true;

        for (chess::Move move : rootMoves)
        {
            if (timeUp(start, budget)) {
                completed = false;
                break; // no time left to even start this move at this depth
            }

            board.makeMove(move);
            SearchDiagnostics diag;
            std::vector<chess::Move> pv;

            // Every root move still gets its own exact(-ish) score —
            // bestMoveThisDepth picks among them by direct comparison, and
            // the debug/PV trail below needs a real number, not just a
            // bound. Aspiration windows don't change that, only how it's
            // reached: once there's a trustworthy prior score to center on,
            // starting alpha-beta with a narrow window around it lets it
            // cut off far more than proving everything from -inf/+inf each
            // time. A result landing ON the window's edge hasn't actually
            // been bounded (only that the true score lies further out), so
            // that side is widened and the same move re-searched — still on
            // the board, nothing to redo — until the result lands strictly
            // inside, at which point it's exact again.
            int moveScore;
            if (depth >= kAspirationMinDepth && !isMateScore(prevScore)) {
                int delta = kAspirationInitialDelta;
                int windowAlpha = prevScore - delta;
                int windowBeta = prevScore + delta;

                moveScore = -negamax(board, depth - 1, 1, -windowBeta, -windowAlpha, start,
                                      budget, &diag, wantPv ? &pv : nullptr);

                while ((moveScore <= windowAlpha || moveScore >= windowBeta) &&
                       (windowAlpha > -kInfinity || windowBeta < kInfinity) &&
                       !timeUp(start, budget)) {
                    if (moveScore <= windowAlpha) windowAlpha = std::max(-kInfinity, windowAlpha - delta);
                    if (moveScore >= windowBeta) windowBeta = std::min(kInfinity, windowBeta + delta);
                    delta *= 4;
                    moveScore = -negamax(board, depth - 1, 1, -windowBeta, -windowAlpha, start,
                                          budget, &diag, wantPv ? &pv : nullptr);
                }
            } else {
                // Too shallow for a trustworthy prior score yet (or that
                // score was a mate score, which isn't a meaningful
                // centipawn window center) — full window, same as always.
                moveScore = -negamax(board, depth - 1, 1, -kInfinity, kInfinity, start, budget,
                                      &diag, wantPv ? &pv : nullptr);
            }

            if (debugOut) {
                // One-ply breakdown of this move alone (no reply considered), for
                // comparing material vs mobility directly — separate from moveScore,
                // which is the full (possibly multi-ply) negamax result above.
                EvalBreakdown breakdown;
                evaluate(board, &breakdown);
                evalsThisDepth.push_back({ move, moveScore, diag.timedOut, -breakdown.material,
                                           -breakdown.mobility, pv });
            }

            board.unmakeMove(move);

            if (diag.timedOut) {
                // This move's own search got cut short, so its score isn't
                // comparable to the other moves' full-depth scores — the whole
                // depth is unfair, not just this move.
                completed = false;
            }

            if (moveScore > bestScoreThisDepth)
            {
                bestMoveThisDepth = move;
                bestScoreThisDepth = moveScore;
                if (onDepth) bestPvThisDepth = std::move(pv);
            }
        }

        if (!completed) break; // discard this partial depth, keep the last full one

        bestMove = bestMoveThisDepth;
        depthReached = depth;
        prevScore = bestScoreThisDepth;
        if (debugOut) *debugOut = std::move(evalsThisDepth);

        if (onDepth) {
            std::vector<chess::Move> fullPv;
            fullPv.reserve(bestPvThisDepth.size() + 1);
            fullPv.push_back(bestMoveThisDepth);
            fullPv.insert(fullPv.end(), bestPvThisDepth.begin(), bestPvThisDepth.end());
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start);
            onDepth(depth, bestScoreThisDepth, elapsed, g_nodes.load(std::memory_order_relaxed), fullPv);
        }

        if (timeUp(start, budget)) break; // no time for another depth
    }

    result.bestMove = bestMove;
    result.depthReached = depthReached;
}

} // namespace

chess::Move findBestMove(const chess::Board& board, const TimeLimit& limit,
                          std::vector<MoveEval>* debugOut, DepthCallback onDepth) {
    if (auto bookMove = lookupBookMove(board)) {
        return *bookMove; // known opening position: skip the search entirely
    }

    g_nodes.store(0, std::memory_order_relaxed);

    chess::Movelist rootMoves;
    chess::movegen::legalmoves(rootMoves, board);

    if (rootMoves.empty()) {
        return chess::Move{chess::Move::NO_MOVE}; // checkmate or stalemate
    }

    const auto start = std::chrono::steady_clock::now();
    const auto budget = allocateTime(limit, board.sideToMove());

    // limit.depth, if given, is a ceiling on how deep iterative deepening may
    // go — not a depth to jump straight to (that starved later root moves of
    // the shared time budget whenever an earlier move's search ran long).
    const int maxDepth = limit.depth.has_value() ? limit.depth.value() : std::numeric_limits<int>::max();

    // Lazy SMP: every thread runs the exact same iterative-deepening search
    // from this same root, each on its own board copy, all sharing the one
    // transposition table above — a thread's finished work becomes another
    // thread's cache hit, which is what actually makes this faster rather
    // than just duplicated effort. Clamp thread count to something sane;
    // hardware_concurrency() can report 0 if it genuinely doesn't know.
    const unsigned int hw = std::thread::hardware_concurrency();
    const int numThreads = static_cast<int>(std::clamp(hw == 0 ? 4u : hw, 1u, 8u));

    std::vector<ThreadResult> results(numThreads);
    std::vector<std::thread> threads;
    threads.reserve(numThreads);

    for (int i = 0; i < numThreads; ++i) {
        // Only thread 0's debug trail and progress callback are used — both
        // are a diagnostic/report of whichever single thread's progress is
        // being tracked, not of every thread.
        threads.emplace_back(searchWorker, board, rootMoves, maxDepth, i, start, budget,
                              std::ref(results[i]), i == 0 ? debugOut : nullptr,
                              i == 0 ? onDepth : DepthCallback{});
    }
    for (auto& t : threads) t.join();

    // Trust whichever thread actually completed the deepest fully-searched
    // depth — same "only trust a finished depth" rule as before, just
    // picking the best among several independent attempts instead of one.
    int bestIdx = 0;
    for (int i = 1; i < numThreads; ++i) {
        if (results[i].depthReached > results[bestIdx].depthReached) bestIdx = i;
    }

    return results[bestIdx].bestMove;
}


int negamax(chess::Board& board, int depth, int ply, int alpha, int beta,
    std::chrono::steady_clock::time_point start, std::chrono::milliseconds budget,
    SearchDiagnostics* diag, std::vector<chess::Move>* pv) {

    g_nodes.fetch_add(1, std::memory_order_relaxed);

    // A position reached twice before (counting from wherever this board's
    // own history starts) is treated as a draw immediately, same as most
    // engines do for search purposes — the library's own doc comment on
    // isRepetitionFast recommends exactly this (count=1) for an engine.
    // Without this, the search has no notion that repeating is even an
    // option: it can walk straight through a drawn position without
    // realizing it's a draw, or fail to seek a repetition (e.g. perpetual
    // check) when that's actually the losing side's best try.
    if (board.isRepetitionFast(1)) {
        return 0;
    }

    if (depth == 0) {
        return quiescence(board, ply, alpha, beta, start, budget, diag);
    }
    if (timeUp(start, budget)) {
        if (diag) diag->timedOut = true;
        return evaluate(board);
    }

    const bool inCheck = board.inCheck();

    const int originalAlpha = alpha;
    const std::uint64_t hash = board.hash();
    const TTEntry entry = probeTT(hash);
    chess::Move ttMove = chess::Move::NO_MOVE;

    if (entry.hash == hash) {
        ttMove = entry.bestMove; // try it first below, regardless of depth/bound
        if (entry.depth >= depth && !isMateScore(entry.score)) {
            if (entry.bound == Bound::EXACT) return entry.score;
            if (entry.bound == Bound::LOWER) alpha = std::max(alpha, entry.score);
            else if (entry.bound == Bound::UPPER) beta = std::min(beta, entry.score);
            if (alpha >= beta) return entry.score;
        }
    }

    // Reverse futility pruning (a.k.a. static null-move pruning): if the
    // static eval here already clears beta by more than `depth` plies of
    // play could plausibly claw back, this node is going to fail high no
    // matter which move gets played — skip searching any of them. Gated to
    // shallow depth only (the margin needed to stay sound grows with depth)
    // and away from mate scores, same reasoning as null-move pruning below.
    int staticEval = 0;
    bool haveStaticEval = false;
    if (!inCheck && depth <= kMaxStaticPruneDepth && !isMateScore(beta)) {
        staticEval = evaluate(board);
        haveStaticEval = true;
        const int rfpMargin = kRfpMarginPerDepth * depth;
        if (staticEval - rfpMargin >= beta) {
            return staticEval - rfpMargin;
        }
    }

    // Null-move pruning: if we could hand the move straight back to the
    // opponent and they *still* can't reach beta even with a shallower
    // search, our actual move (whatever it is) is even better than that —
    // this whole subtree isn't worth searching at full depth. Skipped in
    // check (passing is illegal there anyway), near mate scores (a reduced
    // search's score isn't trustworthy that close to a forced mate), and
    // without non-pawn material (zugzwang: "doing nothing" can genuinely
    // be the losing side's only good move in a bare king+pawn ending).
    if (!inCheck && depth >= 3 && !isMateScore(beta) &&
        hasNonPawnMaterial(board, board.sideToMove())) {
        const int R = depth >= 6 ? 3 : 2;
        board.makeNullMove();
        int nullScore = -negamax(board, depth - 1 - R, ply + 1, -beta, -beta + 1, start, budget,
                                  diag, nullptr);
        board.unmakeNullMove();
        if (nullScore >= beta) {
            return beta;
        }
    }

    chess::Movelist moves;
    chess::movegen::legalmoves(moves, board);

    if (moves.empty()) {
        // no legal moves here = checkmate or stalemate — evaluate() can't tell
        // the difference (it only counts material), so handle it explicitly.
        // Distance-adjusted: a mate found closer to the root (smaller ply)
        // scores higher for the side delivering it, so the search prefers
        // the fastest mate, and the side getting mated prefers delaying it.
        return inCheck ? -(kMateScore - ply) : 0;
    }

    orderMoves(board, moves, ply, ttMove);

    chess::Move bestMoveHere = moves.front();
    int best = -kInfinity;
    int moveIndex = 0;

    for (chess::Move move : moves) {
        // Equivalent to moveOrderScore(board, move) == 0 (orderMoves already
        // computed that score for every move above) but without redoing the
        // piece-value lookups: moveOrderScore is 0 exactly when a move is
        // neither a capture nor a promotion.
        const bool quiet = !board.isCapture(move) && move.typeOf() != chess::Move::PROMOTION;
        board.makeMove(move);
        const bool givesCheck = board.inCheck();

        std::vector<chess::Move> childPv;
        int score;

        if (moveIndex == 0) {
            // The expected-best move (TT move, or top of MVV-LVA otherwise)
            // always gets a full window — every sibling below is compared
            // against its exact score.
            score = -negamax(board, depth - 1, ply + 1, -beta, -alpha, start, budget, diag,
                              pv ? &childPv : nullptr);
        } else if (haveStaticEval && quiet && !givesCheck && !isMateScore(alpha) &&
                   (staticEval + kFutilityMargins[depth] <= alpha ||
                    moveIndex >= lateMoveThreshold(depth))) {
            // Futility pruning (first condition) / late-move pruning
            // (second): at shallow depth, a quiet move that either can't
            // plausibly reach alpha even with the most optimistic swing, or
            // comes late enough in a well-ordered move list that it almost
            // certainly won't be the exception, isn't worth searching at
            // all — not even at reduced depth. Gated off near mate scores,
            // where a flat centipawn margin doesn't mean anything.
            board.unmakeMove(move);
            ++moveIndex;
            continue;
        } else {
            // Late move reductions: a quiet move tried this late, with
            // decent move ordering already having tried the promising
            // moves first, is unlikely to be the best one — search it
            // shallower first and only pay for the full depth if it
            // actually looks like it might matter. Scales with both depth
            // and how late the move is: the deeper the remaining search and
            // the further down the (already-sorted) list a quiet move sits,
            // the less a reduced look is risking. A move that gives check
            // is never reduced: checks are forcing (the reply set shrinks to
            // escapes), and a reduced search is exactly how a short forced
            // mating sequence starting with a quiet check goes unnoticed.
            int reduction = 0;
            if (depth >= 3 && moveIndex >= 3 && quiet && !inCheck && !givesCheck) {
                reduction = 1;
                if (depth >= 6 && moveIndex >= 6) reduction += 1;
                if (depth >= 10 && moveIndex >= 12) reduction += 1;
            }
            const int reducedDepth = std::max(0, depth - 1 - reduction);

            // Principal variation search: every non-principal move first
            // gets a cheap null-window probe ("can this even beat alpha?")
            // instead of a full-window search. Alpha-beta proves the exact
            // same cutoffs either way when the probe fails, for a fraction
            // of the cost; it only needs the expensive full-window
            // re-search on the rare move that actually improves alpha.
            score = -negamax(board, reducedDepth, ply + 1, -alpha - 1, -alpha, start,
                              budget, diag, nullptr);

            if (score > alpha && reduction > 0) {
                // The reduced search found something worth a second look —
                // confirm it's real before trusting it, at full depth.
                score = -negamax(board, depth - 1, ply + 1, -alpha - 1, -alpha, start, budget,
                                  diag, nullptr);
            }

            if (score > alpha && score < beta) {
                // Genuinely beat the null window: this could be the new
                // best move, so it earns the real full-window search.
                score = -negamax(board, depth - 1, ply + 1, -beta, -alpha, start, budget, diag,
                                  pv ? &childPv : nullptr);
            }
        }

        board.unmakeMove(move);
        ++moveIndex;

        if (score > best) {
            best = score;
            bestMoveHere = move;
            if (pv) {
                pv->clear();
                pv->push_back(move);
                pv->insert(pv->end(), childPv.begin(), childPv.end());
            }
        }

        alpha = std::max(alpha, score);
        if (alpha >= beta) {
            // Beta cutoff: whoever moved us into this position already has a
            // better alternative elsewhere, so they'd never let the game
            // reach this branch — no point scoring the remaining siblings.
            // A quiet move that pulled this off is worth remembering: as a
            // killer (tried early next time this ply comes up) and in the
            // history table (a standing bias toward this [from,to] whenever
            // a concrete killer slot doesn't match).
            if (quiet && ply < kMaxPly) {
                if (g_killers[ply][0] != move) {
                    g_killers[ply][1] = g_killers[ply][0];
                    g_killers[ply][0] = move;
                }
                g_history[static_cast<int>(board.sideToMove())][move.from().index()]
                         [move.to().index()] += depth * depth;
            }
            break;
        }
    }

    const Bound bound = best <= originalAlpha ? Bound::UPPER : (best >= beta ? Bound::LOWER : Bound::EXACT);
    storeTT(hash, depth, best, bound, bestMoveHere);

    return best;
}

int quiescence(chess::Board& board, int ply, int alpha, int beta,
    std::chrono::steady_clock::time_point start, std::chrono::milliseconds budget,
    SearchDiagnostics* diag, bool allowChecks) {

    g_nodes.fetch_add(1, std::memory_order_relaxed);

    if (timeUp(start, budget)) {
        if (diag) diag->timedOut = true;
        return evaluate(board);
    }

    const bool inCheck = board.inCheck();

    // Not in check: "doing nothing further" (stand pat) is itself a legal
    // option worth comparing against — this is what stops the search from
    // chasing a capture that doesn't actually improve the position.
    if (!inCheck) {
        int standPat = evaluate(board);
        if (standPat >= beta) return standPat;
        alpha = std::max(alpha, standPat);
    }

    chess::Movelist moves;
    if (inCheck) {
        // In check, "quiet" isn't meaningful — every legal reply matters,
        // since there may be no way out at all (checkmate).
        chess::movegen::legalmoves(moves, board);
    } else if (allowChecks) {
        // allowChecks only holds at the first call from negamax, never
        // recursively, so the full-movegen cost below is bounded to once
        // per quiescence *entry*, not paid at every recursive node — unlike
        // the plain-capture case right below, which is the overwhelming
        // majority of quiescence calls and can't afford it. Needs every
        // legal move (not just captures) to find the quiet ones that give
        // check — a quiet move that gives check is just as forcing as a
        // capture, and the one extra ply this costs is what catches a short
        // mating sequence that a plain capture-only qsearch would stand-pat
        // right past.
        chess::Movelist all;
        chess::movegen::legalmoves(all, board);
        for (chess::Move m : all) {
            if (board.isCapture(m) || m.typeOf() == chess::Move::PROMOTION) {
                moves.add(m);
                continue;
            }
            board.makeMove(m);
            const bool checks = board.inCheck();
            board.unmakeMove(m);
            if (checks) moves.add(m);
        }
    } else {
        // The common case: generating the full legal move list just to
        // filter it down to captures was the single biggest cost in
        // quiescence (this runs far more often than negamax itself does),
        // since the quiet knight/bishop/rook/queen/king moves that make up
        // most of a legal move list are generated only to be thrown away.
        // CAPTURE mode generates captures directly — including capturing
        // promotions — skipping all of that. The one thing it deliberately
        // skips is non-capturing promotions (see generatePawnMoves: "Skip
        // quiet promotions if we are only generating captures"), so those
        // are picked up separately below, restricted to pawns only — still
        // cheap, since restricting the piece mask skips generating quiet
        // moves for every other piece type, which is the expensive part.
        chess::movegen::legalmoves<chess::movegen::MoveGenType::CAPTURE>(moves, board);

        chess::Movelist pawnMoves;
        chess::movegen::legalmoves<chess::movegen::MoveGenType::ALL>(pawnMoves, board,
                                                                       chess::PieceGenType::PAWN);
        for (chess::Move m : pawnMoves) {
            if (m.typeOf() == chess::Move::PROMOTION && !board.isCapture(m)) {
                moves.add(m);
            }
        }
    }

    if (moves.empty()) {
        // No legal replies while in check = checkmate; otherwise, simply no
        // more captures worth considering — alpha already holds the best of
        // the stand-pat score and whatever captures were tried before this.
        return inCheck ? -(kMateScore - ply) : alpha;
    }

    orderMoves(board, moves, ply);

    for (chess::Move move : moves) {
        board.makeMove(move);
        int score = -quiescence(board, ply + 1, -beta, -alpha, start, budget, diag, false);
        board.unmakeMove(move);

        if (score > alpha) {
            alpha = score;
            if (alpha >= beta) break;
        }
    }

    return alpha;
}

} // namespace engine
