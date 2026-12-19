#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#
# The quick lane: ctest without the extra style lanes (the QML suite under
# org.kde.desktop, org.kde.breeze and FluentWinUI3, and the storm under
# org.kde.desktop), which carry the ctest label extra_style. Meant for the
# runs between changes. The gate runs the whole suite and does not use this.
#
#   tools/test-quick.sh <build-dir> [ctest arguments]
#
# Does not build; see docs/testing.md.
set -euo pipefail

if [[ $# -lt 1 || ! -d $1 ]]; then
    echo "usage: $0 <build-dir> [ctest arguments]" >&2
    exit 2
fi
build=$1
shift
exec ctest --test-dir "$build" -LE extra_style "$@"
