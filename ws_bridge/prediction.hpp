#pragma once
// Turns a predict_move request into the "resulting FEN" reply, using engine_core.
// No networking here, so it can be unit-tested directly.

#include <optional>
#include <string>
#include <string_view>

#include <chess.hpp>

#include "engine/time_manager.hpp"

namespace bot {

/// Maps a mode name (as advertised at registration) to search limits.
/// Modes are opaque to the backend; this is where we decide what they mean.
/// TODO: tune these once the real search exists.
engine::TimeLimit timeLimitForMode(std::string_view mode);

/// Loads a FEN, rejecting malformed positions (bad syntax, missing kings).
bool loadFen(chess::Board& board, std::string_view fen, std::string& error);

/// Applies exactly one legal move to a copy of `root` and returns the full
/// six-field FEN of the resulting position. std::nullopt if the move is illegal.
std::optional<std::string> resultingFen(const chess::Board& root, chess::Move move);

/// The protocol only ever sends a bare FEN per request — no move history, no
/// game id — so without this, every call to the engine starts from a
/// position-only snapshot with zero memory of the game so far. That makes
/// real repetitions invisible to the engine's own repetition detection: it
/// can only ever see a repeat if its *own* search happens to recreate one
/// within its lookahead, never "the actual game has already been through
/// this position twice before." This reconstructs real history across
/// calls by applying moves instead of re-loading a FEN whenever possible,
/// and auto-detects a new game starting whenever the incoming FEN doesn't
/// follow from the tracked position by any single legal move.
class GameTracker {
public:
    /// Returns a board for `fen` that carries real move history when this
    /// position continues the previously tracked game, or a fresh one (no
    /// history) if it doesn't — i.e. a new game just started.
    const chess::Board& advance(std::string_view fen);

    /// Extends the tracked history with the engine's own chosen move, so
    /// the next advance() call can recognize the opponent's reply as a
    /// continuation instead of mistaking it for a new game.
    void applyOwnMove(chess::Move move);

private:
    chess::Board board_;
    bool hasPosition_ = false;
};

/// Full pipeline: FEN + mode -> engine search -> resulting FEN.
/// Returns std::nullopt and fills `error` if the FEN is invalid or there is no
/// legal move (the caller must then disconnect, not invent a reply). `tracker`
/// carries real game history across calls so the engine's repetition
/// detection can see actual repeats, not just ones within one search's own
/// lookahead; pass the same GameTracker for every request on one connection.
std::optional<std::string> answerPrediction(GameTracker& tracker,
                                            std::string_view fen,
                                            std::string_view mode,
                                            std::string& error);

} // namespace bot
