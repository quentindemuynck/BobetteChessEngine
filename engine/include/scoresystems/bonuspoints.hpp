#pragma once

namespace engine::bonuspoints
{
	const int CASTLING_RIGHTS = 50;
	const int DOUBLE_PAWNS = -30;
	const int ISOLATED_PAWN = -30;
	const int CONNECTED_ROOKS = 80;

	// Per square in the opponent's half that's attacked by us and not
	// contested back by them at all — "safely" controlled space.
	const int SPACE_CONTROL = 6;

	// Scales how much a "safe" attack on a higher-value enemy piece is
	// worth, per 100 points of value difference between the attacker and
	// the attacked piece (roughly per pawn's worth of advantage).
	const int SAFE_THREAT_PER_PAWN = 15;

	// Per rank advanced (beyond its start square) for a pawn on the wing
	// opposite the castled king — safe to push there since it's not
	// exposing your own king, unlike pushing the shield in front of it.
	const int PAWN_STORM_PER_RANK = 8;
}