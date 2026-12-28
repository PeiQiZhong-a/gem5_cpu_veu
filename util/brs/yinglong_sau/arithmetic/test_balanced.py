"""Exhaustive scalar encoding checks, plus bounds on all K=16 partials."""
import unittest
from balanced import digits


class BalancedTest(unittest.TestCase):
    def test_int16_and_int8(self):
        for nbits, base, planes in [(16,5,7), (8,7,3)]:
            half = 1 << (nbits-1)
            inputs = list(range(-half, half))
            parts = list(digits(inputs, base, planes))
            self.assertEqual(len(parts), planes)
            self.assertTrue(all(abs(d) <= base//2 for p in parts for d in p))
            decoded = [sum(d*base**i for i,d in enumerate(row)) for row in zip(*parts)]
            self.assertEqual(decoded, inputs)

    def test_bounds(self):
        self.assertLessEqual(16*2*3,127)
        self.assertLess(16*sum(2*5**i for i in range(7))*sum(3*7**j for j in range(3)), 1 << 31)

    def test_insufficient_planes(self):
        with self.assertRaises(ValueError):
            list(digits([32767],5,6))


if __name__ == '__main__':
    unittest.main()
