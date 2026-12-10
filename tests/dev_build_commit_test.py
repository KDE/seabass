#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

"""The commit a build names must be the one it was built from (#320).

A dev build directory is configured once and then rebuilt as the working
tree moves, so the generated commit header has to match git describe of
the source tree after a build, not the describe the directory was
configured with. Skip-free: with no git or no .git, the expected text is
the empty string, which is also what the header must say. Any other
channel is configured from the tag it releases, so its header keeps the
configure-time value passed in as the fourth argument.
"""

import re
import shutil
import subprocess
import sys
import unittest
from pathlib import Path


class DevBuildCommitTest(unittest.TestCase):
    def test_generated_commit_matches_the_source_tree(self):
        source_dir = Path(sys.argv[1])
        generated_dir = Path(sys.argv[2])
        channel = sys.argv[3]
        configure_describe = sys.argv[4] if len(sys.argv) > 4 else ""
        cmake = sys.argv[5] if len(sys.argv) > 5 else ""
        build_dir = sys.argv[6] if len(sys.argv) > 6 else ""

        # ctest never builds: after a commit made since the last build the
        # header is stale. Run the refresh a build would run, and only that
        # (the target depends on nothing).
        if channel == "dev" and cmake and build_dir:
            subprocess.run([cmake, "--build", build_dir, "--target", "seabass_git_describe"],
                           check=True, capture_output=True)

        header = generated_dir / "seabass_commit.hpp"
        text = header.read_text(encoding="utf-8")
        match = re.search(r'Commit = "([^"]*)"', text)
        self.assertIsNotNone(match, f"no Commit string in {header}")
        written = match.group(1)

        if channel == "dev":
            git = shutil.which("git")
            if git and (source_dir / ".git").exists():
                expected = subprocess.run(
                    [git, "describe", "--always", "--dirty", "--abbrev=8"],
                    cwd=source_dir, capture_output=True, text=True, check=True
                ).stdout.strip()
            else:
                expected = ""
        else:
            expected = configure_describe

        self.assertEqual(
            written, expected,
            f"{header} says Commit = \"{written}\", but the source tree "
            f"describes as \"{expected}\" (channel {channel}); a build without "
            "a reconfigure in between must still name the commit it built from",
        )


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])
