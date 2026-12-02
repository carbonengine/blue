# Copyright © 2026 CCP ehf.

import os
import shutil
import sys
import tempfile
import threading
import time
import unittest

import blue
import scheduler


class TestClipboard(unittest.TestCase):
    """
    These tests need a desktop session with a working clipboard. On Linux that also means one of
    the clipboard tools (wl-clipboard, xclip or xsel). Where the clipboard is unavailable, e.g. on
    a headless build agent, the tests are skipped rather than failed.
    """

    def _setOrSkip(self, text):
        try:
            blue.clipboard.SetClipboardData(text)
        except OSError as e:
            self.skipTest('clipboard not available: %s' % e)

    # TODO: Skipped on Windows due to a possible existing bug, requires exploration.
    @unittest.skipIf(sys.platform == 'win32', 'Possible existing bug on Windows, requires exploration')
    # TODO: Skipped on Linux until carbon-core's UTF8ToWide can be used for non-ASCII text.
    @unittest.skipIf(sys.platform.startswith('linux'), 'Non-ASCII clipboard text not supported on Linux yet')
    def testUnicodeRoundTrip(self):
        text = 'Clipboard þæð 日本語 \U0001F680'
        self._setOrSkip(text)
        self.assertEqual(blue.clipboard.GetClipboardUnicode(), text)

    def testAsciiRoundTripAsString(self):
        self._setOrSkip('plain ascii text')
        self.assertEqual(blue.clipboard.GetClipboardString(), 'plain ascii text')

    def testMultilineRoundTrip(self):
        text = 'line one\nline two\n\nline four'
        self._setOrSkip(text)
        self.assertEqual(blue.clipboard.GetClipboardUnicode(), text)

    def testSetRejectsNonText(self):
        with self.assertRaises(TypeError):
            blue.clipboard.SetClipboardData(1234)


@unittest.skipUnless(sys.platform.startswith('linux'), 'Linux runs command line clipboard tools')
class TestLinuxClipboardWaiting(unittest.TestCase):
    """
    Replaces wl-paste with a fake tool that answers slowly, to check how the clipboard waits for
    the tool. The test runner runs each test in a tasklet while pumping blue, so clipboard calls
    made directly from a test yield while they wait.
    """

    FAKE_TEXT = 'fake clipboard text'

    def setUp(self):
        self._toolDirectory = tempfile.mkdtemp()
        self._savedEnvironment = {name: os.environ.get(name) for name in ('PATH', 'WAYLAND_DISPLAY', 'DISPLAY')}
        os.environ['PATH'] = self._toolDirectory + os.pathsep + os.environ.get('PATH', '')
        os.environ['WAYLAND_DISPLAY'] = 'fake-wayland'
        os.environ.pop('DISPLAY', None)

    def tearDown(self):
        for name, value in self._savedEnvironment.items():
            if value is None:
                os.environ.pop(name, None)
            else:
                os.environ[name] = value
        shutil.rmtree(self._toolDirectory)

    def _installFakePaste(self, script):
        path = os.path.join(self._toolDirectory, 'wl-paste')
        with open(path, 'w') as f:
            f.write('#!/bin/sh\n' + script + '\n')
        os.chmod(path, 0o755)

    def _installSlowPaste(self):
        self._installFakePaste('sleep 0.3\nprintf "%s"' % self.FAKE_TEXT)

    def _installHungPaste(self):
        # exec, so that killing the tool doesn't leave an orphaned sleep behind
        self._installFakePaste('exec sleep 30')

    def _startTicker(self):
        """Starts a tasklet that counts frames until stopped, to see whether other tasklets run."""
        state = {'ticks': 0, 'running': True}

        def tick():
            while state['running']:
                state['ticks'] += 1
                blue.synchro.Yield()

        scheduler.tasklet(tick)()
        return state

    def testOtherTaskletsRunWhileWaiting(self):
        self._installSlowPaste()
        ticker = self._startTicker()
        try:
            text = blue.clipboard.GetClipboardString()
        finally:
            ticker['running'] = False
        self.assertEqual(text, self.FAKE_TEXT)
        self.assertGreater(ticker['ticks'], 0)

    def testUnresponsiveToolTimesOut(self):
        self._installHungPaste()
        ticker = self._startTicker()
        start = time.monotonic()
        try:
            # A timeout is a failure to talk to the clipboard, not an empty clipboard
            with self.assertRaises(OSError):
                blue.clipboard.GetClipboardString()
        finally:
            ticker['running'] = False
        elapsed = time.monotonic() - start
        self.assertLess(elapsed, 10)
        self.assertGreater(ticker['ticks'], 0)

    def testThreadWithoutTaskletsBlocksAndSucceeds(self):
        # A plain thread can't yield, so the call blocks that thread like on Windows and macOS
        self._installSlowPaste()
        results = []
        thread = threading.Thread(target=lambda: results.append(blue.clipboard.GetClipboardString()))
        thread.start()
        while thread.is_alive():
            blue.synchro.Yield()
        thread.join()
        self.assertEqual(results, [self.FAKE_TEXT])
