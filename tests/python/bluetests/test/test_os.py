# Copyright © 2026 CCP ehf.

import os
import sys
import unittest

import blue
from bluetests import flavor


# Other build flavors are named differently, for example exefile_internal, so they are not found.
# macOS is an existing bug that needs its own fix.
@unittest.skipUnless(flavor == 'release', 'GetExeFilePids only finds the release exefile')
@unittest.skipIf(sys.platform == 'darwin', 'GetExeFilePids looks for "Exefile" on macOS, but it is built as "exefile"')
class TestGetExeFilePids(unittest.TestCase):
    def testReturnsListOfPositiveInts(self):
        pids = blue.os.GetExeFilePids()
        self.assertIsInstance(pids, list)
        self.assertTrue(pids, 'the list should at least contain this process')
        for pid in pids:
            self.assertIsInstance(pid, int)
            self.assertGreater(pid, 0)

    def testIncludesCurrentProcess(self):
        # The tests run inside exefile, so this process must be found
        self.assertIn(os.getpid(), blue.os.GetExeFilePids())

    def testListsNoDuplicates(self):
        pids = blue.os.GetExeFilePids()
        self.assertEqual(len(pids), len(set(pids)))


class TestGetExeFilePidsArguments(unittest.TestCase):
    def testRejectsArguments(self):
        with self.assertRaises(TypeError):
            blue.os.GetExeFilePids(1)


class TestGetSystemTimeNow(unittest.TestCase):
    def testIsExposedAndReturnsInt(self):
        self.assertIsInstance(blue.os.GetSystemTimeNow(), int)
