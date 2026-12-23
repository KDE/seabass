#!/usr/bin/env bash

# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

# The one way to push HEAD to a branch on Invent.
#
#   tools/push-invent.sh <branch>        check only, push nothing
#   tools/push-invent.sh <branch> --go   check, then push
#
# It does every check before the push, in a fixed order, so that none
# depends on someone remembering it:
#   1. the worktree is clean, and `reuse lint` accepts it (CI's licence
#      check, which turns the whole pipeline red);
#   2. HEAD contains origin/<branch> after a fetch (no merge, no force);
#   3. under 100 new commits (Invent's limit for one push);
#   4. each new commit: author and committer Sebastian Kügler
#      <sebas@kde.org>, no AI trailer, no line KDE's server acts on (BUG:,
#      CCBUG:), not dated in the future;
#   5. no pipeline on the branch is running, pending or created (the push
#      would cancel it), and manual jobs nobody pressed are named;
#   6. the push itself, with the explicit refspec HEAD:refs/heads/<branch>.
# .githooks/pre-push repeats check 5 and the trailer check for any push
# to Invent; the author, date and count checks live only here.

set -euo pipefail

branch="${1:?usage: tools/push-invent.sh <branch> [--go]}"
go="${2:-}"
remote=origin
api="https://invent.kde.org/api/v4/projects/multimedia%2Fseabass"
fail() { echo "push-invent: $*" >&2; exit 1; }

case "$(git remote get-url "$remote")" in
    *invent.kde.org*multimedia/seabass*) ;;
    *) fail "remote $remote is not Invent's multimedia/seabass" ;;
esac

# 1
[ -z "$(git status --porcelain --untracked-files=no)" ] || fail "the worktree has uncommitted changes"
command -v reuse >/dev/null || fail "reuse is not installed: CI's licence check cannot be run here"
reuse lint >/dev/null 2>&1 || fail "reuse lint fails, as it would in CI: run it to see which file"

# 2
base=""
if git ls-remote --exit-code "$remote" "refs/heads/$branch" >/dev/null; then
    git fetch --quiet "$remote" "+refs/heads/$branch:refs/remotes/$remote/$branch" || fail "fetch of $branch failed"
    base="$remote/$branch"
fi
if [ -n "$base" ]; then
    git merge-base --is-ancestor "$base" HEAD || fail "HEAD does not contain $base: rebase onto it first"
    range="$base..HEAD"
else
    echo "push-invent: $branch is new on Invent"
    range="$(git rev-parse "$remote/master")..HEAD"
fi

# 3
count="$(git rev-list --count "$range")"
[ "$count" -gt 0 ] || fail "nothing to push"
[ "$count" -lt 100 ] || fail "$count commits: Invent takes under 100 per push, push in parts"

# 4
now="$(date +%s)"
bad=0
while read -r sha; do
    who="$(git log -1 --format='%an <%ae>|%cn <%ce>' "$sha")"
    [ "$who" = "Sebastian Kügler <sebas@kde.org>|Sebastian Kügler <sebas@kde.org>" ] \
        || { echo "  $sha: author/committer is $who" >&2; bad=1; }
    git log -1 --format='%B' "$sha" | grep -qiE '^(co-authored-by:[[:space:]]*claude|claude-session:)' \
        && { echo "  $sha: carries an AI trailer" >&2; bad=1; }
    # Invent acts on these lines: a comment on bugs.kde.org, or a mail. Our
    # tickets are on GitHub, where the numbers are other ones.
    git log -1 --format='%B' "$sha" | grep -qE '^[[:space:]]*(BUGS?|CCBUGS?|FEATURE|CCMAIL):' \
        && { echo "  $sha: has a BUG:, CCBUG:, FEATURE: or CCMAIL: line, which KDE's server acts on" >&2; bad=1; }
    for stamp in "$(git log -1 --format='%at' "$sha")" "$(git log -1 --format='%ct' "$sha")"; do
        [ "$stamp" -le "$now" ] || { echo "  $sha: dated in the future" >&2; bad=1; }
    done
done < <(git rev-list "$range")
[ "$bad" = 0 ] || fail "commit checks failed (above)"

# 5
enc="$(jq -rn --arg r "$branch" '$r|@uri')"
pipes="$(curl -fsS --max-time 20 "$api/pipelines?ref=$enc&per_page=100")" || fail "could not ask Invent about pipelines"
busy="$(jq -r '[.[] | select(.status|test("^(running|pending|created|waiting_for_resource|preparing|scheduled)$")) | "\(.id) (\(.status))"] | join(", ")' <<<"$pipes")"
[ -z "$busy" ] || fail "pipeline(s) $busy on $branch would be cancelled. Wait, or ask Sebastian."
manual="$(jq -r '[.[] | select(.status=="manual") | .id] | join(" ")' <<<"$pipes")"
for id in $manual; do
    jobs="$(curl -fsS --max-time 20 "$api/pipelines/$id/jobs?per_page=100&scope[]=manual" | jq -r '[.[].name] | join(", ")')"
    echo "push-invent: note: pipeline $id has unpressed manual jobs ($jobs); a push does not cancel them, but a job pressed there before the push would be"
done

echo "push-invent: $count commit(s) $range to $branch, all checks passed"
git log --oneline "$range"

# 6
if [ "$go" != "--go" ]; then
    echo "push-invent: check only. Add --go to push."
    exit 0
fi
git push "$remote" "HEAD:refs/heads/$branch"
