"""Texel tuning via logistic regression.

evaluate() is linear in every tunable constant (see features.py), so fitting
them against real game outcomes is exactly logistic regression: predict
sigmoid(eval(position) / 400) and minimize squared error against the actual
game result (1.0/0.5/0.0) from the side-to-move's perspective. 400 is the
standard "centipawns per sigmoid e-fold" scale used across engines — it's
what keeps tuned weights directly comparable to the existing hand-picked
centipawn constants, rather than tuning in some arbitrary rescaled unit.

Usage: python tune.py <positions.txt> <output_weights.json>
"""
import json
import sys

import chess
import numpy as np
import scipy.sparse
import scipy.optimize

from features import extract_features, FEATURE_NAMES, FEATURE_INDEX
import initial_weights

SCALE = 400.0


def load_positions(path: str):
    fens, results = [], []
    with open(path, "r", encoding="utf-8") as f:
        for line in f:
            fen, result = line.rstrip("\n").rsplit(";", 1)
            fens.append(fen)
            results.append(float(result))
    return fens, np.array(results, dtype=np.float64)


def build_feature_matrix(fens: list[str]) -> scipy.sparse.csr_matrix:
    rows, cols, data = [], [], []
    for i, fen in enumerate(fens):
        board = chess.Board(fen)
        for name, value in extract_features(board).items():
            rows.append(i)
            cols.append(FEATURE_INDEX[name])
            data.append(value)
        if i % 50000 == 0:
            print(f"  features: {i}/{len(fens)}", file=sys.stderr)
    return scipy.sparse.csr_matrix((data, (rows, cols)), shape=(len(fens), len(FEATURE_NAMES)))


def loss_and_grad(w: np.ndarray, X: scipy.sparse.csr_matrix, y: np.ndarray, w0: np.ndarray):
    # Sum, not mean: a single quiet mid-game position is a very weak,
    # noisy predictor of the eventual game result on its own (that's
    # inherent to chess, not a bug) — averaging the per-sample gradient over
    # several hundred thousand samples shrinks it to a scale where an L2
    # term pulling back toward w0, or even scipy's own default convergence
    # tolerances, swamp the real signal after a couple of steps (confirmed:
    # an earlier run with mean+L2 "converged" after moving weights by at
    # most 0.01). Summing keeps the gradient at a scale where plain L-BFGS-B
    # with its own defaults actually has room to work.
    s = X.dot(w)
    p = 1.0 / (1.0 + np.exp(-s / SCALE))
    err = p - y

    loss = float(np.sum(err ** 2))
    d = (2.0 / SCALE) * err * p * (1.0 - p)
    grad = X.T.dot(d)
    return loss, grad


def main() -> None:
    positions_path, out_path = sys.argv[1], sys.argv[2]

    print("loading positions...", file=sys.stderr)
    fens, y = load_positions(positions_path)
    print(f"{len(fens)} positions loaded", file=sys.stderr)

    print("extracting features...", file=sys.stderr)
    X = build_feature_matrix(fens)
    print(f"feature matrix: {X.shape}, nnz={X.nnz}", file=sys.stderr)

    w0 = initial_weights.build_initial_vector()

    print("optimizing...", file=sys.stderr)
    # Bounded, rather than regularized, against divergence: with 462
    # parameters and no term pulling them back toward w0, a rarely-visited
    # PST square (little data backing it) could otherwise wander
    # arbitrarily far chasing noise in the few samples that do touch it.
    # Generous enough (3x the starting magnitude, plus flat slack for
    # near-zero entries) to still let real tuning happen.
    bounds = [(-3 * abs(v) - 200, 3 * abs(v) + 200) for v in w0]
    result = scipy.optimize.minimize(
        loss_and_grad, w0, args=(X, y, w0), jac=True, method="L-BFGS-B",
        bounds=bounds, options={"maxiter": 3000, "gtol": 1e-8, "ftol": 1e-12},
    )
    print(f"converged: {result.success}, iterations: {result.nit}, "
          f"message: {result.message}", file=sys.stderr)
    print(f"final loss: {result.fun}", file=sys.stderr)

    initial_loss, _ = loss_and_grad(w0, X, y, w0)
    print(f"initial loss (current hand-picked constants): {initial_loss}", file=sys.stderr)

    tuned = {name: float(result.x[i]) for i, name in enumerate(FEATURE_NAMES)}
    with open(out_path, "w", encoding="utf-8") as f:
        json.dump(tuned, f, indent=1)
    print(f"wrote {out_path}", file=sys.stderr)


if __name__ == "__main__":
    main()
