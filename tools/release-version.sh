# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

# What release this build is, from the tag it was triggered by.
#
# Sourced by CI and by tools/release.sh. Sets SEABASS_CHANNEL and
# SEABASS_VERSION from a "releases/<channel>/X.Y.Z" tag, and refuses a
# tag whose version disagrees with CMakeLists.txt -- one version, written
# in one place, and the tag says which commit of it is the release.
#
# Without a tag the ref decides, so no CI variable has to be remembered:
#   branch Seabass/*   the version in CMakeLists.txt says: X.Y.9 and up is a
#                      pre-release of the next train, "beta"; X.Y.0 to X.Y.8
#                      is "stable". (The version cannot tell an alpha from a
#                      beta, so a pre-release package is a beta; tag it
#                      releases/alpha/... to have it called an alpha.)
#   anything else      "dev", which is what a build from a working tree is.
# SEABASS_RELEASE_CHANNEL, when set, overrides that on a branch (to build
# dev on purpose, say); a tag always wins over it. The version comes from
# CMakeLists.txt in every case.

seabass_project_version() {  # <repo root>
    sed -n 's/^project(seabass VERSION \([0-9][0-9.]*\).*/\1/p' "$1/CMakeLists.txt" | head -1
}

# Writes X.Y.Z into project(seabass VERSION ...). A temporary file and a
# rename rather than sed -i, whose syntax differs between GNU and BSD sed
# and so between Linux and the Mac. Fails when the line is not there, or
# when the file does not say the new version afterwards.
seabass_set_project_version() {  # <repo root> <X.Y.Z>
    local file="$1/CMakeLists.txt"
    sed "s/^\(project(seabass VERSION \)[0-9][0-9.]*/\1$2/" "$file" > "$file.version-tmp" \
        && mv "$file.version-tmp" "$file" \
        && [ "$(seabass_project_version "$1")" = "$2" ]
}

# The channel a build gets when no tag names one. CI and the macOS job come
# here; the Craft blueprint (craft-blueprint/qt-apps/seabass/seabass.py) and
# the PowerShell in .gitlab-ci.yml carry copies of this rule, so change all.
seabass_channel_from_ref() {  # <declared version> <branch or empty>
    local declared="$1"
    local branch="${2:-}"
    local explicit="${SEABASS_RELEASE_CHANNEL:-}"
    if [ -n "$explicit" ]; then
        case "$explicit" in
            dev|alpha|beta|stable) echo "$explicit"; return 0 ;;
            *)
                echo "SEABASS_RELEASE_CHANNEL=$explicit: expected dev, alpha, beta or stable" >&2
                return 1
                ;;
        esac
    fi
    case "$branch" in
        Seabass/*)
            local patch="${declared##*.}"
            if [ "$patch" -ge 9 ] 2>/dev/null; then
                echo beta
            else
                echo stable
            fi
            ;;
        *) echo dev ;;
    esac
}

seabass_release_from_tag() {  # <repo root> <tag or empty> [<branch or empty>]
    local root="$1"
    local tag="${2:-}"
    local branch="${3:-}"
    local declared
    declared="$(seabass_project_version "$root")"
    if [ -z "$declared" ]; then
        echo "no version in $root/CMakeLists.txt: expected project(seabass VERSION X.Y.Z ...)" >&2
        return 1
    fi
    if [ -z "$tag" ]; then
        SEABASS_CHANNEL="$(seabass_channel_from_ref "$declared" "$branch")" || return 1
        SEABASS_VERSION="$declared"
        return 0
    fi
    case "$tag" in
        releases/alpha/*|releases/beta/*|releases/stable/*) ;;
        *)
            echo "$tag is not a release tag: expected releases/<alpha|beta|stable>/X.Y.Z" >&2
            return 1
            ;;
    esac
    SEABASS_CHANNEL="${tag#releases/}"
    SEABASS_CHANNEL="${SEABASS_CHANNEL%%/*}"
    SEABASS_VERSION="${tag##*/}"
    case "$SEABASS_VERSION" in
        [0-9]*.[0-9]*.[0-9]*) ;;
        *)
            echo "$SEABASS_VERSION is not a X.Y.Z version" >&2
            return 1
            ;;
    esac
    if [ "$SEABASS_VERSION" != "$declared" ]; then
        # The one mistake this whole scheme exists to prevent: a tag that
        # says 0.3.0 on a tree that builds 0.2.0, and packages, installers
        # and the update check all disagreeing about what people have.
        echo "tag says $SEABASS_VERSION, CMakeLists.txt says $declared" >&2
        echo "bump project(seabass VERSION ...) and commit before tagging" >&2
        return 1
    fi
    return 0
}

# seabass-0.2.1_beta_linux.tar.gz -- the name the website and
# ~/Seabass/releases/<channel>/ both use.
seabass_package_name() {  # <version> <channel> <os> <extension>
    printf 'seabass-%s_%s_%s.%s' "$1" "$2" "$3" "$4"
}
