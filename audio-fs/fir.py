# https://fiiir.com/

from __future__ import print_function
from __future__ import division

import numpy as np

fS = 48000
fL = 10000
N = 63
beta = 7.5

h = np.sinc(2 * fL / fS * (np.arange(N) - (N - 1) / 2))
h *= np.kaiser(N, beta)
h /= np.sum(h)

h *= 32767
h = np.rint(h).astype(np.int16)

print(np.array2string(h, formatter={"int": lambda x: f"{x:+d}"}, separator=", "))
