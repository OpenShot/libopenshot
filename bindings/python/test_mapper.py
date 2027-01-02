# SPDX-License-Identifier: LGPL-3.0-or-later
"""Exercise the lifetime of readers borrowed by the native mapper."""
import gc
import unittest
import weakref

from _test_bindings import openshot


class MapperTests(unittest.TestCase):
    def test_borrowed_reader(self):
        fps = openshot.Fraction(24, 1)
        reader = openshot.DummyReader(fps, 16, 16, 48000, 2, 2.0)
        original = weakref.ref(reader)
        mapper = openshot.FrameMapper(reader, fps, openshot.PULLDOWN_NONE,
                                      48000, 2, openshot.LAYOUT_STEREO)
        del reader
        gc.collect()
        self.assertIsNotNone(original())
        replacement = openshot.DummyReader(fps, 16, 16, 48000, 2, 2.0)
        current = weakref.ref(replacement)
        mapper.Reader(replacement)
        del replacement
        gc.collect()
        self.assertIsNone(original())
        self.assertIsNotNone(current())
        self.assertIsNotNone(mapper.Reader())
        mapper.Open()
        del mapper
        gc.collect()
        self.assertIsNone(current())


if __name__ == "__main__":
    unittest.main()
