#include "engine/search.hpp"

#include <algorithm>
#include <array>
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
// whatever the move generator happened to list last. `preferred`, if given
// (the transposition table's remembered best move for this position), is
// sorted ahead of everything else, since it already proved itself last time.
int moveOrderScore(const chess::Board& board, chess::Move move) {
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

void orderMoves(const chess::Board& board, chess::Movelist& moves,
                 chess::Move preferred = chess::Move::NO_MOVE) {
    const int n = moves.size();
    const std::uint64_t hash = board.hash();

    std::array<std::pair<int, chess::Move>, chess::constants::MAX_MOVES> scored{};
    for (int i = 0; i < n; ++i) {
        chess::Move m = moves[i];
        const int base = moveOrderScore(board, m);
        // Jitter only ever breaks ties among quiet moves (base == 0, every
        // one of them identical otherwise) — it never touches the real
        // MVV-LVA signal between two different captures.
        const int s = (m == preferred) ? std::numeric_limits<int>::max()
                     : base != 0        ? base
                                         : orderJitter(hash, m);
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
                   ThreadResult& result, std::vector<MoveEval>* debugOut) {
    orderMoves(board, rootMoves);
    if (rootMoves.size() > 1) {
        const std::size_t shift = static_cast<std::size_t>(threadIndex) % rootMoves.size();
        std::rotate(rootMoves.begin(), rootMoves.begin() + shift, rootMoves.end());
    }

    chess::Move bestMove = rootMoves.front();
    int depthReached = 0;

    for (int depth = 1; depth <= maxDepth; ++depth) {
        chess::Move bestMoveThisDepth = rootMoves.front();
        int bestScoreThisDepth{ -kInfinity };
        std::vector<MoveEval> evalsThisDepth;
        bool completed = true;

        for (chess::Move move : rootMoves)
        {
            if (std::chrono::steady_clock::now() - start >= budget) {
                completed = false;
                break; // no time left to even start this move at this depth
            }

            board.makeMove(move);
            SearchDiagnostics diag;
            std::vector<chess::Move> pv;
            // Root moves always get a full, unconstrained window: every one of
            // them has to be scored exactly, since bestMoveThisDepth is chosen
            // by comparing these scores directly against each other.
            int moveScore = -negamax(board, depth - 1, 1, -kInfinity, kInfinity, start, budget,
                                      &diag, debugOut ? &pv : nullptr);

            if (debugOut) {
                // One-ply breakdown of this move alone (no reply considered), for
                // comparing material vs mobility directly — separate from moveScore,
                // which is the full (possibly multi-ply) negamax result above.
                EvalBreakdown breakdown;
                evaluate(board, &breakdown);
                evalsThisDepth.push_back({ move, moveScore, diag.timedOut, -breakdown.material,
                                           -breakdown.mobility, std::move(pv) });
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
            }
        }

        if (!completed) break; // discard this partial depth, keep the last full one

        bestMove = bestMoveThisDepth;
        depthReached = depth;
        if (debugOut) *debugOut = std::move(evalsThisDepth);

        if (std::chrono::steady_clock::now() - start >= budget) break; // no time for another depth
    }

    result.bestMove = bestMove;
    result.depthReached = depthReached;
}

} // namespace

chess::Move findBestMove(const chess::Board& board, const TimeLimit& limit,
                          std::vector<MoveEval>* debugOut) {
    if (auto bookMove = lookupBookMove(board)) {
        return *bookMove; // known opening position: skip the search entirely
    }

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
        // Only one thread's debug trail is kept — it's a diagnostic of
        // whichever result actually gets used, not of every thread.
        threads.emplace_back(searchWorker, board, rootMoves, maxDepth, i, start, budget,
                              std::ref(results[i]), i == 0 ? debugOut : nullptr);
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
    if (std::chrono::steady_clock::now() - start >= budget) {
        if (diag) diag->timedOut = true;
        return evaluate(board);
    }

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

    chess::Movelist moves;
    chess::movegen::legalmoves(moves, board);

    if (moves.empty()) {
        // no legal moves here = checkmate or stalemate — evaluate() can't tell
        // the difference (it only counts material), so handle it explicitly.
        // Distance-adjusted: a mate found closer to the root (smaller ply)
        // scores higher for the side delivering it, so the search prefers
        // the fastest mate, and the side getting mated prefers delaying it.
        return board.inCheck() ? -(kMateScore - ply) : 0;
    }

    orderMoves(board, moves, ttMove);

    chess::Move bestMoveHere = moves.front();
    int best = -kInfinity;
    for (chess::Move move : moves) {
        board.makeMove(move);
        std::vector<chess::Move> childPv;
        int score = -negamax(board, depth - 1, ply + 1, -beta, -alpha, start, budget, diag,
                              pv ? &childPv : nullptr);
        board.unmakeMove(move);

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
            break;
        }
    }

    const Bound bound = best <= originalAlpha ? Bound::UPPER : (best >= beta ? Bound::LOWER : Bound::EXACT);
    storeTT(hash, depth, best, bound, bestMoveHere);

    return best;
}

int quiescence(chess::Board& board, int ply, int alpha, int beta,
    std::chrono::steady_clock::time_point start, std::chrono::milliseconds budget,
    SearchDiagnostics* diag) {

    if (std::chrono::steady_clock::now() - start >= budget) {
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
    } else {
        // Captures alone aren't the whole story: a pawn push that promotes
        // is just as forcing as a capture (it's a Move::PROMOTION whether
        // or not it also captures), but MoveGenType::CAPTURE specifically
        // skips non-capturing promotions (see generatePawnMoves — "Skip
        // quiet promotions if we are only generating captures"). Without
        // this, quiescence could stand-pat the instant before a pawn
        // queens for free, since that push never even enters its search.
        chess::Movelist all;
        chess::movegen::legalmoves(all, board);
        for (chess::Move m : all) {
            if (board.isCapture(m) || m.typeOf() == chess::Move::PROMOTION) {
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

    orderMoves(board, moves);

    for (chess::Move move : moves) {
        board.makeMove(move);
        int score = -quiescence(board, ply + 1, -beta, -alpha, start, budget, diag);
        board.unmakeMove(move);

        if (score > alpha) {
            alpha = score;
            if (alpha >= beta) break;
        }
    }

    return alpha;
}

} // namespace engine
