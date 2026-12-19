#!/bin/bash
# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

# suse-gate.sh <worktree name>...: Invent's job suse_tumbleweed_qt612, here, before anything is pushed there.
#
# Runs KDE's own run-ci-build.py (ci-utilities, fresh each time) in KDE's own public image, on a clone of the
# worktree's HEAD, at the path the runner uses. Submodules come from their public URLs as there, so a pin nobody
# else can fetch fails here too. Not the same: 6 cores instead of 12 (SUSE_CORES), a container instead of a VM
# (no systemd, no session of logind's).
#
# Lock: .mekka-heavy.lock, as gate.sh. While it BUILDS it steps aside (container paused, lock released): at once
# for a waiting gate.sh, after SUSE_TURN seconds for anybody else. The tests are never paused: that would look
# like a timing failure.
#
#   SUSE_CORES=6     cores for building and testing, and the -j of both
#   SUSE_TURN=900    seconds of building before another waiter gets the lock
#   SUSE_KEEP=1      keep the build tree (about 3 GB) also when all is green
#   SUSE_ALL_STYLES=1  also run the lanes labelled extra_style (QML under org.kde.desktop, org.kde.breeze and FluentWinUI3);
#                    by default they are left out here, mekka's gate.sh runs them (tools/test-quick.sh)
# Runs on mekka, from ~/Seabass/builds; this copy in tools/ is the one to change.
B=/home/sebas/Seabass/builds
S=$B/suse-ci                       # shared: ccache, the image's stamp, the rerun script
IMG=invent-registry.kde.org/sysadmin/ci-images/suse-qt612:latest
CORES=${SUSE_CORES:-6}; [ "$CORES" -gt 6 ] && CORES=6   # mekka runs hot
TURN=${SUSE_TURN:-900}
LOCK=$B/.mekka-heavy.lock
mkdir -p $S/cache/caches $S/cache/artifacts
[ -s $S/machine-id ] || tr -d - < /proc/sys/kernel/random/uuid > $S/machine-id   # the image has none, and D-Bus wants one

# Asked for a newer one once a day at most. KDE makes it together with the runner's VM image, though not every
# time: the packages can be some days older than Invent's. The date is in the log.
image() {
  local today old; today=$(date +%F); old=$(docker images -q $IMG)
  if [ "$(cat $S/image.date 2>/dev/null)" != "$today" ] || [ -z "$old" ]; then
    if docker pull -q $IMG > $S/image.log 2>&1; then
      echo "$today" > $S/image.date
      [ -n "$old" ] && [ "$old" != "$(docker images -q $IMG)" ] && docker rmi $old > /dev/null 2>&1
    else
      echo "NO NEWER IMAGE: $(tail -n 1 $S/image.log | cut -c1-300)"
    fi
  fi
  echo "image: KDE's of $(docker image inspect -f '{{.Created}}' $IMG | cut -c1-10), asked for a newer one on $(cat $S/image.date)"
  docker run --rm --network none --cap-drop ALL $IMG bash -c '. /etc/os-release; echo "Tumbleweed $VERSION_ID; $(rpm -q --qf "%{NAME} %{VERSION} (%{BUILDTIME:day}); " libQt6Core6 libQt6Quick6 gcc16 cmake libavcodec62 sqlcipher sqlite3 | tr "\n" " ")"'
}

# Who waits for the lock: "gate", "other" or nothing.
waiting() {
  local ino pid found=; ino=$(stat -c %i $LOCK)
  for pid in $(awk -v i=":$ino" '$2 == "->" && index($0, i " ") {print $6}' /proc/locks); do
    grep -qzE '(^|/)gate\.sh$' /proc/$pid/cmdline /proc/$(ps -o ppid= -p $pid | tr -d ' ')/cmdline 2>/dev/null && { echo gate; return; }
    found=other
  done
  echo $found
}

# In the container. No capabilities, no devices, nothing of the host but this run's folder and the ccache.
start() {  # name, command...
  local name=$1; shift
  docker run -d --init --name $name --cap-drop ALL --security-opt no-new-privileges --cpuset-cpus 0-$((CORES - 1)) \
    --memory 24g --shm-size 2g --hostname suse-gate --user 1000:1000 \
    -v $bd/seabass:/builds/multimedia/seabass -v $bd/tmp:/tmp -v $S/cache:/mnt/suse-qt6.12 \
    -v $S/machine-id:/etc/machine-id:ro -w /builds/multimedia/seabass \
    -e CI=true -e CI_JOB_ID=1 -e CI_PROJECT_NAME=seabass -e CI_PROJECT_NAMESPACE=multimedia -e CI_COMMIT_REF_NAME=master \
    -e CI_COMMIT_SHA=$sha -e PYTHON_CPU_COUNT=$CORES -e HOME=/home/user -e USER=user -e LOGNAME=user \
    -e KDECI_PLATFORM_PATH=suse-qt6.12 -e KDECI_CC_CACHE=/mnt/suse-qt6.12/caches/ -e KDECI_CACHE_PATH=/mnt/suse-qt6.12/artifacts/ \
    -e KDECI_GITLAB_SERVER=https://invent.kde.org/ -e KDECI_PACKAGE_PROJECT=teams/ci-artifacts/suse-qt6.12 \
    $IMG bash -lc "$*" > /dev/null
}

# Follows the container to its end, stepping aside while it builds. Exit code: the container's.
follow() {  # name, log
  local name=$1 out=$2 since=$SECONDS who
  docker logs -f $name > $out 2>&1 9>&- &
  while [ "$(docker inspect -f '{{.State.Running}}' $name)" = true ]; do
    sleep 5
    grep -q "^## RUNNING PROJECT TESTS" $out && continue
    who=$(waiting)
    if [ "$who" = gate ] || { [ "$who" = other ] && [ $((SECONDS - since)) -ge $TURN ]; }; then
      docker pause $name > /dev/null 2>&1 || continue
      if grep -q "^## RUNNING PROJECT TESTS" $out; then docker unpause $name > /dev/null; continue; fi
      flock -u 9; local from=$SECONDS; sleep 2; flock 9
      docker unpause $name > /dev/null; paused=$((paused + SECONDS - from)); since=$SECONDS
      echo "stepped aside for $who, $((SECONDS - from)) s"
    fi
  done
  wait $!
  return $(docker inspect -f '{{.State.ExitCode}}' $name)
}

# The failed tests once more, one at a time, set up as the job sets them up.
cat > $S/rerun.py <<'P'
import os, sys, yaml
sys.path.insert(0, 'ci-utilities')
from components import CommonUtils, EnvironmentHandler, TestHandler
c = yaml.safe_load(open('ci-utilities/config/global.yml'))
CommonUtils.recursiveUpdate(c, yaml.safe_load(open('.kde-ci.yml')))
c['Options']['tests-run-in-parallel'] = False
c['Options']['ctest-arguments'] = (c['Options']['ctest-arguments'] or '') + ' --rerun-failed'
here = os.getcwd()
env = EnvironmentHandler.generateFor(installPrefix=here + '/_install', configuration=c)
env.update({k: str(v) for k, v in c['Environment'].items()})
sys.stdout.flush()
sys.exit(0 if TestHandler.run(c, here, here + '/_build', here + '/_install', env) else 1)
P

JOB='git config --global --add safe.directory "*"; python3 -u ci-utilities/run-ci-build.py --project seabass --branch master --platform Linux/Qt6/Shared --run-code-analysis --extra-cmake-args=-DBUILD_WITH_QT6=ON --extra-cmake-args=-DQT_MAJOR_VERSION=6'

failed() { sed -n '/The following tests FAILED/,/^$/p' $1 | grep -E '^\s+[0-9]+ - ' | head -${2:-40}; }
secs() { printf '%d min' $((($1 + 30) / 60)); }

one() {
  local c=suse-gate-$$ rc try t0 paused=0
  echo "== $n $short $(date)"
  [ -n "$(git -C $wt status --porcelain --untracked-files=no)" ] && echo "NOTE: $n has changes that are not committed; only the commit is tested"
  cat $S/image.out; docker image inspect $IMG > /dev/null 2>&1 || { echo "NO IMAGE, nothing run"; return; }
  rm -rf $bd; mkdir -p $bd/tmp/.X11-unix; chmod 1777 $bd/tmp $bd/tmp/.X11-unix
  git clone -q --no-hardlinks --no-checkout $(git -C $wt rev-parse --path-format=absolute --git-common-dir) $bd/seabass \
    && git -C $bd/seabass checkout -q --detach $sha \
    && git clone -q --depth 1 https://invent.kde.org/sysadmin/ci-utilities.git $bd/seabass/ci-utilities \
    && git clone -q --depth 1 https://invent.kde.org/sysadmin/repo-metadata.git $bd/seabass/ci-utilities/repo-metadata \
    || { echo "NO SOURCE, nothing run"; return; }
  # The job and the rerun both read .kde-ci.yml from the clone: leave the extra style lanes out of both.
  if [ "${SUSE_ALL_STYLES:-0}" != 1 ]; then
    sed -i "s|^  ctest-arguments: '|  ctest-arguments: '-LE extra_style |" $bd/seabass/.kde-ci.yml
    grep -q "^  ctest-arguments: '-LE extra_style " $bd/seabass/.kde-ci.yml \
      || { echo "NO LANE FILTER: the -LE extra_style edit of .kde-ci.yml did not land (is the ctest-arguments line still there?), nothing run; SUSE_ALL_STYLES=1 runs all lanes"; return 1; }
  fi
  grep -n "^  ctest-arguments" $bd/seabass/.kde-ci.yml
  cp $S/rerun.py $bd/tmp/rerun.py
  echo "cores $CORES, ci-utilities $(git -C $bd/seabass/ci-utilities log -1 --format='%h of %cs')"
  trap 'docker rm -f '$c' > /dev/null 2>&1' EXIT
  t0=$SECONDS
  for try in 0 1 2 3; do
    start $c "$JOB" && follow $c $bd.job.log; rc=$?
    docker rm -f $c > /dev/null 2>&1
    # As in gate.sh: mekka's compiler crashes at random (heat or memory).
    [ $rc != 0 ] && ! grep -q "^## RUNNING PROJECT TESTS" $bd.job.log && grep -q "internal compiler error" $bd.job.log || break
    echo "COMPILER CRASH, retry $((try + 1)): $(grep -m1 'internal compiler error' $bd.job.log | cut -c1-200)"
  done
  echo "job exit $rc after $(secs $((SECONDS - t0 - paused))), paused $(secs $paused); $(grep -E '^Total Test time' $bd.job.log)"
  if ! grep -q "^## RUNNING PROJECT TESTS" $bd.job.log; then
    echo "BUILD FAILED, no tests run"; grep -nE "CMake Error|error:|FAILED:|^## Failed|fatal:|No space" $bd.job.log | head -12 | cut -c1-240; return
  fi
  grep -E "tests passed" $bd.job.log; failed $bd.job.log
  if [ -n "$(failed $bd.job.log 1)" ]; then
    start $c "git config --global --add safe.directory '*'; python3 -u /tmp/rerun.py" && follow $c $bd.rerun.log
    docker rm -f $c > /dev/null 2>&1
    echo "ONCE MORE, ALONE: $(grep -E 'tests passed' $bd.rerun.log)"
    if [ -n "$(failed $bd.rerun.log 1)" ]; then echo "failed again:"; failed $bd.rerun.log; else echo "all green alone: timing or load, and Invent would still be red"; fi
  fi
  echo "not run or skipped: $(grep -cE "\*\*\*(Not Run|Skipped)" $bd.job.log)"
  echo "disk: build $(du -sh $bd | cut -f1), ccache $(du -sh $S/cache | cut -f1), image $(docker images --format '{{.Size}}' $IMG)"
  [ $rc = 0 ] && [ -z "$SUSE_KEEP" ] && rm -rf $bd
}

(flock 8; image > $S/image.out 2>&1) 8>$S/.image.lock   # before the heavy lock: mostly a download
exec 9>$LOCK; flock 9
for n in "$@"; do
  while [ "$(waiting)" = gate ]; do flock -u 9; sleep 2; flock 9; done   # a gate in line goes first, also one behind us
  wt=/home/sebas/Seabass/worktrees/$n
  sha=$(git -C $wt rev-parse HEAD) || continue; short=${sha:0:8}
  bd=$B/suse-$n-$short
  { one; echo "== done $n $(date)"; } > $bd.log 2>&1
done
