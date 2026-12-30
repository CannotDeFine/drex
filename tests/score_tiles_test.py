"""The optional two-way reducer must agree bit-for-bit with the Python SDK."""

from array import array
import math
from pathlib import Path
from random import Random
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(sys.argv.pop(1)).resolve()))
from drex import ComputeError, _sharded_linear as layer


class ScoreTiles(unittest.TestCase):
    def test_arithmetic(self):
        rng = Random(742)
        # Mix signs, cancellation, subnormals, half-ULP ties and
        # unrelated exponents without overflowing the largest FP32.
        values = [0.0, -0.0, 2**-149, -(2**-149), 1.0, -1.0, 2**-24, 2**24, -(2**24), 2**120]
        a = array("f", [i for i in values for _ in values])
        b = array("f", values * len(values))
        for part in a, b:
            part.extend(math.ldexp(rng.uniform(-1, 1), rng.randrange(-149, 127))
                        for _ in range(512 * 512 - len(part)))
        tiles = [a, a[:5], b, b[:5]]
        with patch.object(layer, "_native", None):
            expected = layer._reduce(tiles, 2, 2)
        actual = layer._reduce(tiles, 2, 2)
        self.assertEqual(len(actual), len(expected))
        for left, right in zip(actual, expected):
            self.assertTrue(left.tobytes() == right.tobytes())
        self.assertEqual(layer._reduce([b, a], 1, 2), [b, a])

    def test_invalid(self):
        for native in [layer._native, None]:
            with patch.object(layer, "_native", native):
                for a, b in ((math.nan, 1), (1, -math.inf), (math.inf, -math.inf), (3e38, 3e38)):
                    with self.assertRaises(ComputeError):
                        layer._reduce([array("f", [1, a]), array("f", [2, b])], 2, 1)
                with self.assertRaises(ComputeError):
                    layer._reduce([array("f", [1]), array("f", [math.nan])], 1, 2)

    def test_native_buffers(self):
        native = layer._native
        self.assertIsNotNone(native)
        for malformed in (b"", bytes(3), bytes(7), bytes(512 * 512 * 4 + 4)):
            with self.assertRaises(ValueError):
                native.add(malformed, malformed)
            with self.assertRaises(ValueError):
                native.finite(malformed)
        with self.assertRaises(ValueError):
            native.add(bytes(4), bytes(8))
        with self.assertRaises(TypeError):
            native.add(1, bytes(4))


if __name__ == "__main__":
    unittest.main()
