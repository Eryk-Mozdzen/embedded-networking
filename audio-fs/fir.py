# https://fiiir.com/

from __future__ import print_function
from __future__ import division

import numpy as np

fS = 48000  # Sampling rate.
fH = 480  # Cutoff frequency.
N = 39  # Filter length, must be odd.

h = np.sinc(2 * fH / fS * (np.arange(N) - (N - 1) / 2))
h *= np.hamming(N)
h /= np.sum(h)

h = -h
h[(N - 1) // 2] += 1

h *= 32767
h = np.rint(h).astype(np.int16)

print(np.array2string(h, formatter={"int": lambda x: f"{x:+d}"}, separator=", "))
