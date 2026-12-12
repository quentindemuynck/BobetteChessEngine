"""Play repeated games vs the Lichess AI, back to back, waiting for each one
to finish (checkmate/resign/draw/timeout) before starting the next.

Usage: python play_ai_loop.py <token> <level> <num_games> [clock_limit] [clock_increment]
"""
import sys
import time

import requests

BASE = "https://lichess.org"


def create_game(token: str, level: int, clock_limit: int, clock_increment: int) -> str:
    r = requests.post(f"{BASE}/api/challenge/ai",
                       headers={"Authorization": f"Bearer {token}"},
                       data={"level": level, "clock.limit": clock_limit,
                             "clock.increment": clock_increment, "color": "random"})
    r.raise_for_status()
    return r.json()["id"]


def wait_for_finish(token: str, game_id: str) -> dict:
    headers = {"Authorization": f"Bearer {token}", "Accept": "application/json"}
    while True:
        r = requests.get(f"{BASE}/game/export/{game_id}", headers=headers)
        r.raise_for_status()
        data = r.json()
        if data.get("status") not in ("created", "started"):
            return data
        time.sleep(3)


def main() -> None:
    token, level, num_games = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
    clock_limit = int(sys.argv[4]) if len(sys.argv) > 4 else 180
    clock_increment = int(sys.argv[5]) if len(sys.argv) > 5 else 0

    wins = losses = draws = 0
    for i in range(num_games):
        game_id = create_game(token, level, clock_limit, clock_increment)
        print(f"[{i + 1}/{num_games}] started {game_id}", flush=True)
        data = wait_for_finish(token, game_id)
        winner = data.get("winner")
        is_white = data.get("players", {}).get("white", {}).get("user", {}).get("name") == "BobetteTheEngine"
        our_color = "white" if is_white else "black"
        if winner is None:
            outcome = "draw"
            draws += 1
        elif winner == our_color:
            outcome = "win"
            wins += 1
        else:
            outcome = "loss"
            losses += 1
        print(f"[{i + 1}/{num_games}] {game_id} finished: status={data.get('status')} "
              f"winner={winner} (we were {our_color}) -> {outcome}  "
              f"(running: {wins}W {losses}L {draws}D)", flush=True)

    print(f"\nFINAL vs level {level}: {wins}W {losses}L {draws}D out of {num_games}")


if __name__ == "__main__":
    main()
