"""Extract quiet (fen, result-from-side-to-move) samples from a Lichess PGN
dump for Texel tuning. Streams the .pgn.zst directly (never decompresses to
disk), stops once it has enough samples instead of reading the whole file.

Usage: python extract_positions.py <input.pgn.zst> <output.txt> <target_count>
"""
import sys
import io
import random

import chess
import chess.pgn
import zstandard


MIN_ELO = 1700
MIN_BASE_SECONDS = 180  # skip bullet: too much flag-induced noise
SKIP_PLIES_EACH_END = 10
SAMPLE_EVERY_N_PLIES = 4


def parse_base_seconds(time_control: str) -> int:
    try:
        return int(time_control.split("+")[0])
    except (ValueError, AttributeError, IndexError):
        return 0


def game_result_white(result: str) -> float | None:
    return {"1-0": 1.0, "0-1": 0.0, "1/2-1/2": 0.5}.get(result)


def main() -> None:
    in_path, out_path, target_count = sys.argv[1], sys.argv[2], int(sys.argv[3])

    rng = random.Random(1234)
    kept = 0
    games_seen = 0
    games_used = 0

    dctx = zstandard.ZstdDecompressor()
    with open(in_path, "rb") as fh, open(out_path, "w", encoding="utf-8") as out:
        reader = dctx.stream_reader(fh)
        text_stream = io.TextIOWrapper(reader, encoding="utf-8", errors="replace")

        while kept < target_count:
            game = chess.pgn.read_game(text_stream)
            if game is None:
                break  # end of file
            games_seen += 1

            headers = game.headers
            result_white = game_result_white(headers.get("Result", ""))
            if result_white is None:
                continue
            if headers.get("Termination", "Normal") != "Normal":
                continue
            try:
                if int(headers.get("WhiteElo", "0")) < MIN_ELO:
                    continue
                if int(headers.get("BlackElo", "0")) < MIN_ELO:
                    continue
            except ValueError:
                continue
            if parse_base_seconds(headers.get("TimeControl", "0+0")) < MIN_BASE_SECONDS:
                continue

            board = game.board()
            moves = list(game.mainline_moves())
            n = len(moves)
            if n < 2 * SKIP_PLIES_EACH_END + SAMPLE_EVERY_N_PLIES:
                continue

            games_used += 1
            # Small random offset per game so "every 4th ply" doesn't always
            # land on the same parity across every game in the set.
            offset = rng.randrange(SAMPLE_EVERY_N_PLIES)

            for ply, move in enumerate(moves):
                was_capture = board.is_capture(move)
                was_promotion = move.promotion is not None
                board.push(move)

                in_range = SKIP_PLIES_EACH_END <= ply < n - SKIP_PLIES_EACH_END
                on_sample_tick = (ply - offset) % SAMPLE_EVERY_N_PLIES == 0
                quiet = not was_capture and not was_promotion and not board.is_check()

                if in_range and on_sample_tick and quiet:
                    result_stm = result_white if board.turn == chess.WHITE else 1.0 - result_white
                    out.write(f"{board.fen()};{result_stm}\n")
                    kept += 1
                    if kept >= target_count:
                        break

            if games_seen % 20000 == 0:
                print(f"games_seen={games_seen} games_used={games_used} kept={kept}",
                      file=sys.stderr)

    print(f"DONE games_seen={games_seen} games_used={games_used} kept={kept}", file=sys.stderr)


if __name__ == "__main__":
    main()
