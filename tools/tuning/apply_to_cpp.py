"""Write tuned weights (from tune.py's output JSON) back into the engine's
C++ headers, replacing the hand-picked constants with the tuned ones.
Rounds every value to the nearest int, matching the existing centipawn-int
style of these files.

Usage: python apply_to_cpp.py <tuned_weights.json> <engine_repo_root>
"""
import json
import sys
from pathlib import Path


def fmt_table(values: list[int], per_line: int = 8) -> str:
    rows = []
    for i in range(0, len(values), per_line):
        row = values[i:i + per_line]
        rows.append("        " + ", ".join(f"{v:>4}" for v in row) + ",")
    return "\n".join(rows)


def write_piecevalues(weights: dict, out_path: Path) -> None:
    pawn = round(weights["material:PAWN"])
    knight = round(weights["material:KNIGHT"])
    bishop = round(weights["material:BISHOP"])
    rook = round(weights["material:ROOK"])
    queen = round(weights["material:QUEEN"])
    out_path.write_text(f"""#pragma once

#include <array>
#include <chess.hpp>

namespace engine::piecevalues {{

    // Texel-tuned (see tools/tuning/) against real Lichess game outcomes,
    // starting from this engine's previous hand-picked values.
    inline constexpr std::array<int, 6> PieceValue = {{
        {pawn},  // PAWN
        {knight},  // KNIGHT
        {bishop},  // BISHOP
        {rook},  // ROOK
        {queen},  // QUEEN
        0     // KING (never captured)
    }};

}}
""", encoding="utf-8")


def write_pst(weights: dict, out_path: Path) -> None:
    def table(name: str) -> list[int]:
        return [round(weights[f"pst:{name}:{i}"]) for i in range(64)]

    pawn, knight, bishop, rook, queen = (table(n) for n in
                                          ("PAWN", "KNIGHT", "BISHOP", "ROOK", "QUEEN"))
    king_mg = table("KING_MG")
    king_eg = table("KING_EG")

    out_path.write_text(f"""#pragma once

#include <array>

namespace engine::pst
{{
    // Texel-tuned (see tools/tuning/) against real Lichess game outcomes,
    // starting from this engine's previous hand-picked tables. Same square
    // indexing as before: a1=0 ... h8=63, White as-is, Black via idx^56.

    constexpr std::array<int, 64> PawnTable = {{
{fmt_table(pawn)}
    }};

    constexpr std::array<int, 64> KnightTable = {{
{fmt_table(knight)}
    }};

    constexpr std::array<int, 64> BishopTable = {{
{fmt_table(bishop)}
    }};

    constexpr std::array<int, 64> RookTable = {{
{fmt_table(rook)}
    }};

    constexpr std::array<int, 64> QueenTable = {{
{fmt_table(queen)}
    }};

    constexpr std::array<int, 64> KingTable = {{
{fmt_table(king_mg)}
    }};

    constexpr std::array<int, 64> EndgameKingTable = {{
{fmt_table(king_eg)}
    }};
}}
""", encoding="utf-8")


def write_bonuspoints(weights: dict, out_path: Path) -> None:
    names = ["CASTLING_RIGHTS", "DOUBLE_PAWNS", "ISOLATED_PAWN", "CONNECTED_ROOKS",
             "SPACE_CONTROL", "SAFE_THREAT_PER_PAWN", "PAWN_STORM_PER_RANK",
             "KING_SHIELD_MISSING", "KING_OPEN_FILE"]
    lines = [f"\tconst int {name} = {round(weights[f'bonus:{name}'])};" for name in names]
    body = "\n".join(lines)
    out_path.write_text(f"""#pragma once

namespace engine::bonuspoints
{{
\t// Texel-tuned (see tools/tuning/) against real Lichess game outcomes,
\t// starting from this engine's previous hand-picked values.
{body}
}}
""", encoding="utf-8")


def main() -> None:
    weights_path, repo_root = sys.argv[1], Path(sys.argv[2])
    weights = json.loads(Path(weights_path).read_text(encoding="utf-8"))

    write_piecevalues(weights, repo_root / "engine/include/scoresystems/piecevalues.hpp")
    write_pst(weights, repo_root / "engine/include/scoresystems/pst.hpp")
    write_bonuspoints(weights, repo_root / "engine/include/scoresystems/bonuspoints.hpp")
    print("wrote piecevalues.hpp, pst.hpp, bonuspoints.hpp")


if __name__ == "__main__":
    main()
