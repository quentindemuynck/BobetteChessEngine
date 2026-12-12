#pragma once

namespace engine::bonuspoints
{
	// Texel-tuned (see tools/tuning/) against real Lichess game outcomes,
	// starting from this engine's previous hand-picked values.
	const int CASTLING_RIGHTS = 2;
	const int DOUBLE_PAWNS = -17;
	const int ISOLATED_PAWN = -6;
	const int CONNECTED_ROOKS = 8;
	const int SPACE_CONTROL = 6;
	const int SAFE_THREAT_PER_PAWN = 5;
	const int PAWN_STORM_PER_RANK = -1;
	const int KING_SHIELD_MISSING = -15;
	const int KING_OPEN_FILE = -24;
}
