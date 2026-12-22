#!/usr/bin/env python3
"""Compare a kupscale-bench --raw dump against the numpy reference executor."""
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vnm  # noqa: E402

model, image, raw = sys.argv[1:4]
meta, w = vnm.load(model)
x = vnm.load_rgb(image) if meta.get("input_channels", 1) == 3 else vnm.load_gray(image)
ref = vnm.run_numpy(meta, w, x)
got = np.fromfile(raw, dtype="<f4").reshape(ref.shape)
err = np.abs(ref - got)
print(f"{meta['name']}: max abs err {err.max():.2e}, mean {err.mean():.2e}, "
      f"pixels > 1/255: {(err > 1 / 255).sum()} of {err.size}")
sys.exit(1 if err.max() > 4e-3 else 0)
