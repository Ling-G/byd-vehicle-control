"""Compare causal rules at the same decision time, without using future samples."""
from itertools import product

# F = far, B = between thresholds, N = near. Sample spacing 400 ms.
# Each trace ends at a prospective write. Labels are synthetic, not telemetry.
DEV = {
    "normal slow": ("FFFBNN", True),
    "normal quick": ("FFNN", True),
    "normal gap": ("FFNB", True),
    "normal dip": ("FFNF", True),
    "normal recovery": ("FFNFFN", True),
    "normal sparse": ("FBN", True),
    "restart": ("NNNN", False),
    "restart middle": ("BBNN", False),
    "restart one dip": ("FNN", False),
    "turn before write": ("FFNFF", False),
    "pass well before write": ("FFNFFF", False),
}

def predict(trace, outside, reverse):
    before, _, after = trace.partition("N")
    observed = ("FF" in before or "FB" in before) if outside == "F*" else "F" * outside in before
    return observed and not after.endswith("F" * reverse)

def evaluate():
    scores = []
    for outside, reverse in product([0, 1, 2, 3, "F*"], range(1, 4)):
        errors = [name for name, (trace, expected) in DEV.items()
                  if predict(trace, outside, reverse) != expected]
        # Reject any known false unlock before comparing missed arrivals.
        score = (sum(not DEV[k][1] for k in errors), sum(DEV[k][1] for k in errors))
        print(f"pre={outside} reverse={reverse}: false grants={score[0]} misses={score[1]} {errors}")
        scores.append((score, outside, reverse))
    best = min(scores, key=lambda score: score[0])
    print("Minimum on development set:", best)
    assert best == ((0, 0), "F*", 2)


def prefix_lower_bound():
    # Hidden labels are not inputs. All classifiers are free to choose each prefix's action.
    traces = [("late pass", "FFNNNFF", 0), ("normal", "FFNNNNN", 1),
              ("early pass", "FFNFFFF", 0), ("hand covers phone", "FFNFFNN", 1)]
    for length in (3, 5, 7):
        keys = sorted({s[:length] for _, s, _ in traces})
        best = len(traces)
        for votes in product((0, 1), repeat=len(keys)):
            f = dict(zip(keys, votes))
            best = min(best, sum(f[s[:length]] != y for _, s, y in traces))
        print(f"{length} observations: at least {best}/{len(traces)} errors on this paired set")
        assert best == (2 if length < 7 else 0)


if __name__ == "__main__":
    evaluate()
    prefix_lower_bound()
