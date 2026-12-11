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
configure-time value passed in as --describe.
"""

import argparse
import re
import shutil
import subprocess
import sys
import unittest
from pathlib import Path


ARGS = None


class DevBuildCommitTest(unittest.TestCase):
    def test_generated_commit_matches_the_source_tree(self):
        source_dir = Path(ARGS.source_dir)
        generated_dir = Path(ARGS.generated_dir)
        channel = ARGS.channel
        configure_describe = ARGS.describe
        cmake = ARGS.cmake
        build_dir = ARGS.build_dir

        # ctest never builds: after a commit made since the last build the
        # header is stale. Run the refresh a build would run, and only that
        # (the target depends on nothing). This can reconfigure a stale build
        # directory, hence RUN_SERIAL on the test.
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
    parser = argparse.ArgumentParser()
    parser.add_argument("--source-dir", required=True)
    parser.add_argument("--generated-dir", required=True)
    parser.add_argument("--channel", required=True)
    parser.add_argument("--describe", default="")
    parser.add_argument("--cmake", default="")
    parser.add_argument("--build-dir", default="")
    ARGS = parser.parse_args()
    unittest.main(argv=[sys.argv[0]])
