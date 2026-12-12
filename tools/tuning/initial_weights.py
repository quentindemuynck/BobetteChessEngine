"""The engine's current hand-picked constants, transcribed from the C++
headers, as the tuner's starting point (and L2-regularization anchor).
Keep this in sync with engine/include/scoresystems/{piecevalues,pst,
bonuspoints}.hpp if those change independently of a tuning run.
"""
import numpy as np

from features import FEATURE_NAMES, FEATURE_INDEX

PIECE_VALUE = {"PAWN": 100, "KNIGHT": 320, "BISHOP": 330, "ROOK": 500, "QUEEN": 900}

PAWN_TABLE = [
    0, 0, 0, 0, 0, 0, 0, 0,
    5, 10, 10, -20, -20, 10, 10, 5,
    5, -5, -10, 0, 0, -10, -5, 5,
    0, 0, 0, 20, 20, 0, 0, 0,
    5, 5, 10, 25, 25, 10, 5, 5,
    15, 15, 30, 45, 45, 30, 15, 15,
    75, 75, 75, 75, 75, 75, 75, 75,
    0, 0, 0, 0, 0, 0, 0, 0,
]
KNIGHT_TABLE = [
    -50, -40, -30, -30, -30, -30, -40, -50,
    -40, -20, 0, 0, 0, 0, -20, -40,
    -30, 0, 10, 15, 15, 10, 0, -30,
    -30, 5, 15, 20, 20, 15, 5, -30,
    -30, 0, 15, 20, 20, 15, 0, -30,
    -30, 5, 10, 15, 15, 10, 5, -30,
    -40, -20, 0, 5, 5, 0, -20, -40,
    -50, -40, -30, -30, -30, -30, -40, -50,
]
BISHOP_TABLE = [
    -20, -10, -10, -10, -10, -10, -10, -20,
    -10, 5, 0, 0, 0, 0, 5, -10,
    -10, 10, 10, 10, 10, 10, 10, -10,
    -10, 0, 10, 10, 10, 10, 0, -10,
    -10, 5, 5, 10, 10, 5, 5, -10,
    -10, 0, 5, 10, 10, 5, 0, -10,
    -10, 0, 0, 0, 0, 0, 0, -10,
    -20, -10, -10, -10, -10, -10, -10, -20,
]
ROOK_TABLE = [
    0, 0, 0, 5, 5, 0, 0, 0,
    -5, 0, 0, 0, 0, 0, 0, -5,
    -5, 0, 0, 0, 0, 0, 0, -5,
    -5, 0, 0, 0, 0, 0, 0, -5,
    -5, 0, 0, 0, 0, 0, 0, -5,
    -5, 0, 0, 0, 0, 0, 0, -5,
    5, 10, 10, 10, 10, 10, 10, 5,
    0, 0, 0, 0, 0, 0, 0, 0,
]
QUEEN_TABLE = [
    -20, -10, -10, -5, -5, -10, -10, -20,
    -10, 0, 5, 0, 0, 5, 0, -10,
    -10, 5, 5, 5, 5, 5, 5, -10,
    -5, 0, 5, 5, 5, 5, 0, -5,
    -5, 0, 5, 5, 5, 5, 0, -5,
    -10, 5, 5, 5, 5, 5, 5, -10,
    -10, 0, 5, 0, 0, 5, 0, -10,
    -20, -10, -10, -5, -5, -10, -10, -20,
]
KING_TABLE_MG = [
    20, 30, 10, 0, 0, 10, 30, 20,
    20, 20, 0, 0, 0, 0, 20, 20,
    -10, -20, -20, -20, -20, -20, -20, -10,
    -20, -30, -30, -40, -40, -30, -30, -20,
    -30, -40, -40, -50, -50, -40, -40, -30,
    -30, -40, -40, -50, -50, -40, -40, -30,
    -30, -40, -40, -50, -50, -40, -40, -30,
    -30, -40, -40, -50, -50, -40, -40, -30,
]
KING_TABLE_EG = [
    -50, -30, -30, -30, -30, -30, -30, -50,
    -30, -30, 0, 0, 0, 0, -30, -30,
    -30, -10, 20, 30, 30, 20, -10, -30,
    -30, -10, 30, 40, 40, 30, -10, -30,
    -30, -10, 30, 40, 40, 30, -10, -30,
    -30, -10, 20, 30, 30, 20, -10, -30,
    -30, -20, -10, 0, 0, -10, -20, -30,
    -50, -40, -30, -20, -20, -30, -40, -50,
]

BONUS = {
    "CASTLING_RIGHTS": 50,
    "DOUBLE_PAWNS": -30,
    "ISOLATED_PAWN": -30,
    "CONNECTED_ROOKS": 80,
    "SPACE_CONTROL": 6,
    "SAFE_THREAT_PER_PAWN": 15,
    "PAWN_STORM_PER_RANK": 8,
    "KING_SHIELD_MISSING": -16,
    "KING_OPEN_FILE": -14,
}


def build_initial_vector() -> np.ndarray:
    w = np.zeros(len(FEATURE_NAMES), dtype=np.float64)

    for name, value in PIECE_VALUE.items():
        w[FEATURE_INDEX[f"material:{name}"]] = value

    for name, table in (("PAWN", PAWN_TABLE), ("KNIGHT", KNIGHT_TABLE),
                        ("BISHOP", BISHOP_TABLE), ("ROOK", ROOK_TABLE),
                        ("QUEEN", QUEEN_TABLE)):
        for idx, value in enumerate(table):
            w[FEATURE_INDEX[f"pst:{name}:{idx}"]] = value

    for idx, value in enumerate(KING_TABLE_MG):
        w[FEATURE_INDEX[f"pst:KING_MG:{idx}"]] = value
    for idx, value in enumerate(KING_TABLE_EG):
        w[FEATURE_INDEX[f"pst:KING_EG:{idx}"]] = value

    for name, value in BONUS.items():
        w[FEATURE_INDEX[f"bonus:{name}"]] = value

    return w
