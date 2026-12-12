#include "prediction.hpp"

#include <algorithm>
#include <chrono>
#include <iostream>

#include "engine/search.hpp"

namespace bot {

engine::TimeLimit timeLimitForMode(std::string_view mode) {
    using namespace std::chrono_literals;
    engine::TimeLimit limit;
    if (mode == "eagle") {
        limit.moveTime = 2000ms;
        limit.depth = 1;
    } else if (mode == "fast") {
        limit.moveTime = 9900000ms;
        limit.depth = 2;
    }
    else if (mode == "medium") {
        limit.moveTime = 9900000ms;
        limit.depth = 4;
    }
    else if (mode == "deep") {
        limit.moveTime = 9900000ms;
        limit.depth = 8;
    }
    else if (mode == "extreme") {
        limit.moveTime = 9900000ms;
        limit.depth = 10;
    }
    else if (mode == "wanton") {
        limit.moveTime = 9900000ms;
        limit.depth = 12;
    }
    else if (mode == "magnus") {
        limit.moveTime = 9900000ms;
        limit.depth = 14;
    }
    else {
        limit.moveTime = 1000ms; // unknown mode: sensible default
    }
    return limit;
}

bool loadFen(chess::Board& board, std::string_view fen, std::string& error) {
    if (!board.setFen(fen)) {
        error = "malformed FEN";
        return false;
    }
    const auto whiteKings = board.pieces(chess::PieceType::KING, chess::Color::WHITE).count();
    const auto blackKings = board.pieces(chess::PieceType::KING, chess::Color::BLACK).count();
    if (whiteKings != 1 || blackKings != 1) {
        error = "FEN must have exactly one king per side";
        return false;
    }
    return true;
}

std::optional<std::string> resultingFen(const chess::Board& root, chess::Move move) {
    chess::Movelist legal;
    chess::movegen::legalmoves(legal, root);
    if (std::find(legal.begin(), legal.end(), move) == legal.end()) {
        return std::nullopt;
    }

    chess::Board next = root; // never touch the root: apply exactly one move to a copy
    next.makeMove(move);
    return next.getFen(true); // all six fields, including both counters
}

const chess::Board& GameTracker::advance(std::string_view fen) {
    chess::Board target;
    target.setFen(fen); // the position we must search from either way

    if (!hasPosition_) {
        board_ = target;
        hasPosition_ = true;
        return board_;
    }

    // Does the opponent's (or our own re-synced) move explain the jump from
    // the tracked position to this new one? Comparing by hash rather than
    // FEN text is what the rest of the engine already trusts for "same
    // position" (see the transposition table / repetition detection), and
    // it naturally ignores the halfmove/fullmove counters, which aren't
    // part of a position's identity anyway.
    chess::Movelist legal;
    chess::movegen::legalmoves(legal, board_);
    for (chess::Move m : legal) {
        chess::Board candidate = board_;
        candidate.makeMove(m);
        if (candidate.hash() == target.hash()) {
            board_ = candidate; // same object: history is preserved, now one move longer
            return board_;
        }
    }

    // No single legal move reaches this FEN from where we were: a new game
    // just started (or we otherwise lost sync) — reset history, fresh.
    board_ = target;
    return board_;
}

void GameTracker::applyOwnMove(chess::Move move) {
    if (hasPosition_) board_.makeMove(move);
}

std::optional<std::string> answerPrediction(GameTracker& tracker,
                                            std::string_view fen,
                                            std::string_view mode,
                                            std::string& error) {
    chess::Board validation;
    if (!loadFen(validation, fen, error)) {
        return std::nullopt;
    }

    const chess::Board& board = tracker.advance(fen);

    std::vector<engine::MoveEval> debug;
    const chess::Move best = engine::findBestMove(board, timeLimitForMode(mode), &debug);

    // Only the move actually chosen, plus the line it expects to follow.
    const auto chosen = std::find_if(debug.begin(), debug.end(),
        [&](const engine::MoveEval& e) { return e.move == best; });
    if (chosen != debug.end()) {
        std::cerr << "  [eval] chosen " << chess::uci::moveToUci(chosen->move)
                   << " score=" << chosen->score
                   << " (material=" << chosen->materialScore << " mobility=" << chosen->mobilityScore << ")"
                   << (chosen->timedOut ? " [TIMED OUT]" : "") << " pv:";
        for (chess::Move m : chosen->pv) std::cerr << " " << chess::uci::moveToUci(m);
        std::cerr << "\n";
    }

    if (best == chess::Move::NO_MOVE) {
        error = "no legal move in position (checkmate or stalemate)";
        return std::nullopt;
    }

    auto reply = resultingFen(board, best);
    if (!reply) {
        error = "engine returned an illegal move: " + chess::uci::moveToUci(best);
        return std::nullopt;
    }

    // Extend tracked history with our own move now, so the *next* call's
    // advance() recognizes the opponent's reply as a continuation.
    tracker.applyOwnMove(best);
    return reply;
}

} // namespace bot
