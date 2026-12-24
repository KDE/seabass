<!--
SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>

SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# #453 tests waiting for the product

Plan: reviews/20261224-plan-453.md (outside the repository). The rule
(#430 round 2, 24 Dec): a cue point counts as on today's beat up to 20 ms
beside it. It objects when the new grid would leave it more than 5 ms
further from a beat than today.

Every name of the new API is in tests/restore_over_cues_453.hpp. The files
here use the new API throughout, so they do not compile against today's
code and are not registered in CMake. Once the product is in, the build
step moves each file into the place named in its header comment and
registers it.

- restored_grid_over_cues_test.cpp: plan test 1. Unit test of
  restoredGridOverCues() with a fake EngineRowGridAndCues (#430's port).
  New test target.
- metadata_analysis_restore_offer_cases.inc: plan test 5, the planner.
  Included by tests/metadata_analysis_backup_test.cpp in an
  `#if SEABASS_HAS_RESTORE_OVER_CUES` block.
- qml/BeatGridsWaveformsPage_453.qml: plan test 6. Test functions to add to
  tests/qml/tst_BeatGridsWaveformsPage.qml.
- qml/MetadataRestorePage_453.qml: plan test 6. Test functions to add to
  tests/qml/tst_MetadataRestorePage.qml.
  The page tests also need one new fixture call each; their headers name it.

Tests 2, 3 and 4 and the Restore original analysis test live in their
registered files. What they say with today's API runs now. Their
new-API checks sit in `#if SEABASS_HAS_RESTORE_OVER_CUES` blocks.
