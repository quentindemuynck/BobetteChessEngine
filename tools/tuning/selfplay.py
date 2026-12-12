"""Head-to-head self-play between two UCI engine binaries, to verify a
tuning/eval change is an actual improvement before trusting the fitted
numbers alone — Texel tuning's loss metric is a proxy, not ground truth.

Usage: python selfplay.py <engine_a.exe> <engine_b.exe> <num_games> <depth>
"""
import os
import sys

import chess
import chess.engine

MAX_PLIES = 220


def play_one(white_path: str, black_path: str, depth: int) -> str:
    white = chess.engine.SimpleEngine.popen_uci(white_path)
    black = chess.engine.SimpleEngine.popen_uci(black_path)
    board = chess.Board()
    try:
        while not board.is_game_over(claim_draw=True) and board.ply() < MAX_PLIES:
            engine = white if board.turn == chess.WHITE else black
            result = engine.play(board, chess.engine.Limit(depth=depth))
            if result.move is None:
                break
            board.push(result.move)
        if board.ply() >= MAX_PLIES:
            return "1/2-1/2"
        return board.result(claim_draw=True)
    finally:
        white.quit()
        black.quit()


def main() -> None:
    engine_a, engine_b = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    num_games, depth = int(sys.argv[3]), int(sys.argv[4])

    a_wins = b_wins = draws = 0
    for g in range(num_games):
        a_is_white = g % 2 == 0
        white_path, black_path = (engine_a, engine_b) if a_is_white else (engine_b, engine_a)
        result = play_one(white_path, black_path, depth)

        if result == "1-0":
            winner = "A" if a_is_white else "B"
        elif result == "0-1":
            winner = "B" if a_is_white else "A"
        else:
            winner = "draw"

        if winner == "A":
            a_wins += 1
        elif winner == "B":
            b_wins += 1
        else:
            draws += 1

        print(f"game {g + 1}/{num_games}: A={'white' if a_is_white else 'black'} "
              f"result={result} winner={winner}  "
              f"(running: A={a_wins} B={b_wins} draw={draws})", flush=True)

    print(f"\nFINAL: A wins={a_wins} B wins={b_wins} draws={draws} "
          f"(A score: {a_wins + draws * 0.5}/{num_games})")


if __name__ == "__main__":
    main()
