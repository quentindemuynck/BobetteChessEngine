"""Feature extraction mirroring engine/src/evaluate.cpp term-for-term.

evaluate() is linear in every one of its tunable constants: each term is
(some constant) * (some count/indicator derived from the position). That
means Texel tuning reduces to logistic regression — this module's only job
is computing, for a given position, the *coefficient* of each tunable
constant (the thing the constant gets multiplied by in evaluate()), from the
point of view of the side to move, exactly like evaluate() itself does.

Keeping this a faithful translation of evaluate.cpp (not a simplification)
matters: a feature that doesn't match what the C++ actually computes would
tune a constant for a different quantity than the one it's multiplied by at
search time.
"""
import chess

PIECE_TYPES_NONKING = [chess.PAWN, chess.KNIGHT, chess.BISHOP, chess.ROOK, chess.QUEEN]
PST_TABLE_NAMES = {
    chess.PAWN: "PAWN", chess.KNIGHT: "KNIGHT", chess.BISHOP: "BISHOP",
    chess.ROOK: "ROOK", chess.QUEEN: "QUEEN",
}

MAX_PHASE_MATERIAL = 24


def build_feature_names() -> list[str]:
    names = [f"material:{PST_TABLE_NAMES[pt]}" for pt in PIECE_TYPES_NONKING]
    for pt in PIECE_TYPES_NONKING:
        for idx in range(64):
            names.append(f"pst:{PST_TABLE_NAMES[pt]}:{idx}")
    for idx in range(64):
        names.append(f"pst:KING_MG:{idx}")
    for idx in range(64):
        names.append(f"pst:KING_EG:{idx}")
    names += [
        "bonus:CASTLING_RIGHTS",
        "bonus:DOUBLE_PAWNS",
        "bonus:ISOLATED_PAWN",
        "bonus:CONNECTED_ROOKS",
        "bonus:SPACE_CONTROL",
        "bonus:SAFE_THREAT_PER_PAWN",
        "bonus:PAWN_STORM_PER_RANK",
        "bonus:KING_SHIELD_MISSING",
        "bonus:KING_OPEN_FILE",
    ]
    return names


FEATURE_NAMES = build_feature_names()
FEATURE_INDEX = {name: i for i, name in enumerate(FEATURE_NAMES)}


def _mirrored_index(square: int, color: bool) -> int:
    return square if color == chess.WHITE else square ^ 56


def _has_castled(board: chess.Board, color: bool) -> bool:
    king_sq = board.king(color)
    if color == chess.WHITE:
        return king_sq in (chess.G1, chess.C1)
    return king_sq in (chess.G8, chess.C8)


def extract_features(board: chess.Board) -> dict[str, float]:
    engine_side = board.turn
    feats: dict[str, float] = {}

    def add(name: str, value: float) -> None:
        if value:
            feats[name] = feats.get(name, 0.0) + value

    phase_material = 0
    for color in (chess.WHITE, chess.BLACK):
        phase_material += len(board.pieces(chess.KNIGHT, color)) * 1
        phase_material += len(board.pieces(chess.BISHOP, color)) * 1
        phase_material += len(board.pieces(chess.ROOK, color)) * 2
        phase_material += len(board.pieces(chess.QUEEN, color)) * 4
    phase = min(1.0, phase_material / MAX_PHASE_MATERIAL)

    attacks_by_color = {chess.WHITE: chess.SquareSet(), chess.BLACK: chess.SquareSet()}

    for color in (chess.WHITE, chess.BLACK):
        sign = 1.0 if color == engine_side else -1.0

        for pt in PIECE_TYPES_NONKING:
            squares = board.pieces(pt, color)
            add(f"material:{PST_TABLE_NAMES[pt]}", sign * len(squares))
            for sq in squares:
                idx = _mirrored_index(sq, color)
                add(f"pst:{PST_TABLE_NAMES[pt]}:{idx}", sign)
                attacks_by_color[color] |= board.attacks(sq)

        king_sq = board.king(color)
        king_idx = _mirrored_index(king_sq, color)
        add(f"pst:KING_MG:{king_idx}", sign * phase)
        add(f"pst:KING_EG:{king_idx}", sign * (1.0 - phase))
        attacks_by_color[color] |= board.attacks(king_sq)

        castled = _has_castled(board, color)
        if board.has_castling_rights(color) or castled:
            add("bonus:CASTLING_RIGHTS", sign)

        pawns = board.pieces(chess.PAWN, color)
        for f in range(8):
            on_file = [sq for sq in pawns if chess.square_file(sq) == f]
            if not on_file:
                continue
            if len(on_file) > 1:
                add("bonus:DOUBLE_PAWNS", sign * (len(on_file) - 1))
            neighbor_has_pawn = any(
                chess.square_file(sq) in (f - 1, f + 1) for sq in pawns
            )
            if not neighbor_has_pawn:
                add("bonus:ISOLATED_PAWN", sign * len(on_file))

        if castled:
            king_file = chess.square_file(king_sq)
            king_on_kingside = king_file >= 4
            for sq in pawns:
                file = chess.square_file(sq)
                if (file >= 4) == king_on_kingside:
                    continue
                rank = chess.square_rank(sq)
                advancement = (rank - 1) if color == chess.WHITE else (6 - rank)
                if advancement > 0:
                    add("bonus:PAWN_STORM_PER_RANK", sign * advancement)

        rooks = board.pieces(chess.ROOK, color)
        for f in range(8):
            on_file = sorted(sq for sq in rooks if chess.square_file(sq) == f)
            if len(on_file) > 1:
                lo, hi = on_file[0], on_file[-1]
                gap = chess.SquareSet(range(lo + 8, hi, 8))
                if not (gap & board.occupied):
                    add("bonus:CONNECTED_ROOKS", sign * (len(on_file) - 1))
        for r in range(8):
            on_rank = sorted(sq for sq in rooks if chess.square_rank(sq) == r)
            if len(on_rank) > 1:
                lo, hi = on_rank[0], on_rank[-1]
                gap = chess.SquareSet(range(lo + 1, hi))
                if not (gap & board.occupied):
                    add("bonus:CONNECTED_ROOKS", sign * (len(on_rank) - 1))

        # King safety: based on the king's *current* square, not gated on
        # having castled (matches evaluate.cpp's rationale exactly).
        king_file = chess.square_file(king_sq)
        lo, hi = max(0, king_file - 1), min(7, king_file + 1)
        enemy_pawns = board.pieces(chess.PAWN, not color)
        shield_missing = 0
        open_file = 0
        for f in range(lo, hi + 1):
            own_on_file = any(chess.square_file(sq) == f for sq in pawns)
            if own_on_file:
                continue
            shield_missing += 1
            if not any(chess.square_file(sq) == f for sq in enemy_pawns):
                open_file += 1
        add("bonus:KING_SHIELD_MISSING", sign * shield_missing * phase)
        add("bonus:KING_OPEN_FILE", sign * open_file * phase)

    piece_value = {chess.PAWN: 100, chess.KNIGHT: 320, chess.BISHOP: 330,
                   chess.ROOK: 500, chess.QUEEN: 900}

    for color in (chess.WHITE, chess.BLACK):
        sign = 1.0 if color == engine_side else -1.0
        opponent = not color

        enemy_half = chess.SquareSet(chess.BB_RANK_5 | chess.BB_RANK_6 |
                                      chess.BB_RANK_7 | chess.BB_RANK_8) if color == chess.WHITE \
            else chess.SquareSet(chess.BB_RANK_1 | chess.BB_RANK_2 |
                                  chess.BB_RANK_3 | chess.BB_RANK_4)
        safe_space = attacks_by_color[color] & enemy_half & ~attacks_by_color[opponent]
        add("bonus:SPACE_CONTROL", sign * len(safe_space))

        enemy_pieces = board.occupied_co[opponent] & ~board.pieces_mask(chess.KING, opponent)
        for sq in chess.SquareSet(enemy_pieces):
            enemy_type = board.piece_type_at(sq)
            enemy_value = piece_value[enemy_type]

            my_attackers = board.attackers(color, sq)
            if not my_attackers:
                continue
            cheapest = min(piece_value.get(board.piece_type_at(a), 0) for a in my_attackers)
            if cheapest >= enemy_value:
                continue

            their_defenders = board.attackers(opponent, sq)
            if len(their_defenders) > len(my_attackers):
                continue

            value_diff = enemy_value - cheapest
            add("bonus:SAFE_THREAT_PER_PAWN", sign * (value_diff / 100))

    return feats
