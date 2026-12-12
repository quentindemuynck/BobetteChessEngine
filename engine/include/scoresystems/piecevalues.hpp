#pragma once

#include <array>
#include <chess.hpp>

namespace engine::piecevalues {

    // Texel-tuned (see tools/tuning/) against real Lichess game outcomes,
    // starting from this engine's previous hand-picked values.
    inline constexpr std::array<int, 6> PieceValue = {
        100,  // PAWN
        261,  // KNIGHT
        278,  // BISHOP
        417,  // ROOK
        772,  // QUEEN
        0     // KING (never captured)
    };

}
