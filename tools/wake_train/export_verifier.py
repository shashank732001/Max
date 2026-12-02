"""Convert an openWakeWord custom verifier .pkl (Pipeline: Flatten, StandardScaler, LogisticRegression) to the JSON
that src/wake/oww_policy.cpp loads: {"n":1536,"mean":[],"scale":[],"coef":[],"intercept":f}.

  python export_verifier.py hey_max_verifier.pkl hey_max_verifier.json
"""
import json, pickle, sys

def convert(pkl, out):
    pipe = pickle.load(open(pkl, "rb"))
    steps = [s for _, s in pipe.steps]
    sc = next(s for s in steps if hasattr(s, "mean_"))
    lr = next(s for s in steps if hasattr(s, "coef_"))
    assert list(lr.classes_) == [0, 1] and lr.coef_.shape == (1, 1536) and len(sc.mean_) == 1536, "unexpected verifier shape"
    json.dump({"n": 1536, "mean": sc.mean_.tolist(), "scale": sc.scale_.tolist(),
               "coef": lr.coef_[0].tolist(), "intercept": float(lr.intercept_[0])}, open(out, "w"))

if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    convert(*sys.argv[1:])
