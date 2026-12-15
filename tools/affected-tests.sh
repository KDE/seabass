#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#
# The tests a change can affect, for the runs between changes. The gate runs
# everything; this is a shortcut that errs towards more.
#
#   tools/affected-tests.sh <build-dir> <base-ref> [--run] [--list] [-v] [--commit REV | --files FILE] [-- ctest arguments]
#
# Looks at `git diff <base-ref>` (so the commits up to HEAD and the uncommitted
# changes; untracked files too). Prints a ctest -R regex, one anchored name per
# test, on stdout and what it decided on stderr. --list prints the names, one
# per line. --run runs them with ctest. --commit REV looks at that commit
# alone, for judging the tool.
#
# What maps to what, from the build directory's own records (it must have been
# built once: ninja's header dependencies are what is read):
#   - a test's own objects' sources and headers (ninja -t deps of the
#     objects its executable is linked from, not the libraries it links);
#   - the files named in its command and environment, and what its scripts
#     name in turn (tests/*.sh, fixtures);
#   - a QML test: its tst_*.qml and every QML file or script it names, down
#     the chain; a C++ change reaches it where a QML file names a type from
#     the C++ file's own object.
# A .cpp stands for its same-named header too.
#   - indirect users through the static seabass_core library: the library's
#     own objects are read too (ninja deps again). An object that includes a
#     changed header makes its own header changed in turn, down the chain, so
#     a change to pdb_writer.cpp also reaches the tests that include what
#     includes pdb_writer.hpp. This over-approximates (a library file is not
#     necessarily used through its header) and errs towards more tests.
#   - the lint tests (ctest label `lint`: the ones that read the source tree
#     at run time) are added to every selection, and are the answer when only
#     tools/ or tests/ files changed: no build dependency shows what they scan.
# More than that is run: anything it cannot map (a file no test knows), any
# CMakeLists.txt or *.cmake, a header that more than half of the tests
# include, a missing build or deps. Then the answer is the whole quick lane
# (tools/test-quick.sh: everything but the extra_style lanes) and --run does that;
# without --run, stdout is a ctest -R regex of exactly the quick lane's tests.
# A C++ file under src/gui that no QML type's name maps to is also that
# answer (controllers registered by context property, say): the QML side is
# unknown. On Windows (MSVC) the objects are .obj and linked through response
# files, which this does not read: the answer there is always the quick lane.
# -v prints, on stderr, which changed file selected each test.
set -euo pipefail

if [[ $# -lt 2 || ! -d $1 ]]; then
    sed -n '8,12p' "$0" | sed 's/^# \{0,1\}//' >&2
    exit 2
fi
build=$1
base=$2
shift 2
run=0 list=0 verbose=0 commit= filesfrom= ctestargs=()
while [[ $# -gt 0 ]]; do
    case $1 in
        --run) run=1 ;;
        --list) list=1 ;;
        -v|--verbose) verbose=1 ;;
        --commit) commit=$2; shift ;;
        --files) filesfrom=$2; shift ;;
        --) shift; ctestargs=("$@"); break ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
    shift
done
here=$(cd "$(dirname "$0")" && pwd)
root=$(git -C "$here" rev-parse --show-toplevel 2>/dev/null || dirname "$here")

if [[ -n $filesfrom ]]; then
    files=$(cat "$filesfrom")
elif [[ -n $commit ]]; then
    files=$(git -C "$root" diff --name-only "$commit^" "$commit")
else
    files=$( { git -C "$root" diff --name-only "$base"; git -C "$root" ls-files -o --exclude-standard; } | sort -u)
fi

out=$(CHANGED="$files" ROOT="$root" VERBOSE="$verbose" python3 -I - "$build" <<'PY'
import json, os, re, subprocess, sys, collections

build = os.path.realpath(sys.argv[1])
root = os.environ["ROOT"]
changed = [f for f in os.environ["CHANGED"].split("\n") if f]

def full(why):
    print("FULL\t" + why)
    sys.exit(0)

if not changed:
    print("NONE\tno changed files")
    sys.exit(0)

IGNORE = re.compile(r"^(docs/|LICENSES/|po/|\.reuse/|REUSE\.toml|\.gitignore|\.gitattributes|.*\.md$)")
CMAKE = re.compile(r"(^|/)(CMakeLists\.txt|[^/]*\.cmake|\.kde-ci\.yml|\.gitmodules)$|^cmake/|^third_party/")

todo = []
for f in changed:
    if CMAKE.search(f):
        full("build files changed: " + f)
    if IGNORE.match(f):
        continue
    todo.append(f)
if not todo:
    print("NONE\tonly documentation and the like changed")
    sys.exit(0)

# ---- the tests
try:
    tj = subprocess.run(["ctest", "--test-dir", build, "--show-only=json-v1"], capture_output=True, check=True).stdout
    tests = json.loads(tj)["tests"]
    cache = open(os.path.join(build, "CMakeCache.txt")).read()
    cachedir = re.search(r"^CMAKE_CACHEFILE_DIR:INTERNAL=(.*)$", cache, re.M).group(1)
    home = re.search(r"^CMAKE_HOME_DIRECTORY:INTERNAL=(.*)$", cache, re.M).group(1)
    deps_txt = subprocess.run(["ninja", "-C", build, "-t", "deps"], capture_output=True, check=True, text=True).stdout
    ninja_file = open(os.path.join(build, "build.ninja")).read()
except Exception as e:
    full("no usable build directory (%s)" % e)

if os.path.realpath(home) != os.path.realpath(root):
    print("ERROR\tthe build directory belongs to %s, this script and its git diff to %s" % (home, root))
    sys.exit(0)

_rel = {}
def rel(p, cwd=build):
    key = (p, cwd)
    if key not in _rel:
        q = os.path.normpath(p if os.path.isabs(p) else os.path.join(cwd, p))
        r = os.path.relpath(q, home)
        _rel[key] = None if r.startswith("..") else r
    return _rel[key]

# object -> files it was built from
objdeps = {}
cur = None
for line in deps_txt.split("\n"):
    if not line:
        continue
    if line[0] != " ":
        cur = line.split(":")[0]
        objdeps[cur] = set()
    else:
        r = rel(line.strip())
        if r:
            objdeps[cur].add(r)

# executable (absolute) -> its own objects
exe_objs = {}
for m in re.finditer(r"^build (\S+): CXX_EXECUTABLE_LINKER__\S+ ([^\n]*)$", ninja_file, re.M):
    ins = []
    for t in m.group(2).split():
        if t.startswith("|"):
            break
        if t.endswith(".o"):
            ins.append(t)
    exe_objs[os.path.normpath(os.path.join(build, m.group(1)))] = ins

ref_re = re.compile(r"[\w./-]+\.(?:sh|py|cmake|qml|js|json)\b")
def scripts_named(rp, depth=2):
    found = set()
    if depth == 0 or not rp.endswith((".sh", ".py", ".cmake")):
        return found
    try:
        text = open(os.path.join(home, rp), errors="replace").read()
    except OSError:
        return found
    for m in ref_re.finditer(text):
        for cand in (m.group(0), "tests/" + m.group(0), "tools/" + m.group(0)):
            if os.path.isfile(os.path.join(home, cand)) and cand != rp:
                found.add(cand)
                found |= scripts_named(cand, depth - 1)
                break
    return found

QML_EXE = os.path.join(build, "seabass_qml_tests")
tinfo = {}   # name -> dict(files=set, qmlfile=str|None, qmlexe=bool, extra=bool)
for t in tests:
    name = t["name"]
    props = {p["name"]: p["value"] for p in t["properties"]}
    labels = props.get("LABELS", [])
    toks = list(t.get("command", []))
    for e in props.get("ENVIRONMENT", []):
        toks += re.split(r"[=:;]", e, maxsplit=1)[-1].split(":")
    toks = [build + x[len(cachedir):] if x.startswith(cachedir + "/") else x for x in toks]
    files, qmlfile, qmlexe = set(), None, False
    for i, tok in enumerate(toks):
        if tok == "-input" and i + 1 < len(toks):
            qmlfile = rel(toks[i + 1])
        if not tok.startswith("/") and not tok.startswith("tests") and not tok.startswith("tools"):
            continue
        ap = os.path.normpath(tok if os.path.isabs(tok) else os.path.join(home, tok))
        if ap == QML_EXE:
            qmlexe = True
        elif ap in exe_objs:
            for o in exe_objs[ap]:
                files |= objdeps.get(o, set())
        r = rel(ap, home)
        if r and os.path.lexists(ap):
            if os.path.isdir(ap):
                files.add(r.rstrip("/") + "/")
            else:
                files.add(r)
                files |= scripts_named(r)
    tinfo[name] = dict(files=files, qmlfile=qmlfile, qmlexe=qmlexe, extra="extra_style" in labels, lint="lint" in labels)

universe = [n for n in tinfo if not tinfo[n]["extra"]]
lint = [n for n in universe if tinfo[n]["lint"]]

# ---- QML: who names whom
qml_files = {}
for d, _, fs in os.walk(os.path.join(home, "src")):
    for f in fs:
        if f.endswith((".qml", ".js", ".frag", ".vert", ".glsl")):
            qml_files[os.path.relpath(os.path.join(d, f), home)] = None
for d in ("tests/qml", "tests/qml-storm", "tests/qml-shader"):
    for dd, _, fs in os.walk(os.path.join(home, d)):
        for f in fs:
            if f.endswith((".qml", ".js")):
                qml_files[os.path.relpath(os.path.join(dd, f), home)] = None
def stem(p):
    return os.path.basename(p).split(".")[0]
def code_of(p):
    # comments name things that are not used
    tx = open(os.path.join(home, p), errors="replace").read()
    tx = re.sub(r"/\*.*?\*/", " ", tx, flags=re.S)
    return re.sub(r"(?m)(^|[^:\"'])//.*$", r"\1", tx)
text = {p: code_of(p) for p in qml_files}
by_word = collections.defaultdict(set)
for p in qml_files:
    by_word[os.path.basename(p)].add(p)
    if p.endswith(".qml"):
        by_word[stem(p)].add(p)
words = re.compile(r"[A-Za-z_][\w.-]*")
names_in = {}
for p, tx in text.items():
    ws = set(words.findall(tx))
    # Format.format, Foo.Bar, Foo.qml: each part names something too
    for w in list(ws):
        if "." in w or "-" in w:
            ws.update(x for x in re.split(r"[.\-]", w) if x)
    # a file named in a string ("Foo.qml", "shader.frag.qsb") or a type used by name
    names_in[p] = ws
used_by = collections.defaultdict(set)   # file -> files that name it
for p, ws in names_in.items():
    for w in ws:
        for q in by_word.get(w, ()):
            if q != p:
                used_by[q].add(p)
        if w.endswith(".qsb"):
            for q in by_word.get(w[:-4], ()):
                if q != p:
                    used_by[q].add(p)
def users_closure(f):
    seen, stack = {f}, [f]
    while stack:
        for u in used_by.get(stack.pop(), ()):
            if u not in seen:
                seen.add(u); stack.append(u)
    return seen
def camel(s):
    return "".join(x[:1].upper() + x[1:] for x in s.split("_"))
qml_exe_objs = exe_objs.get(QML_EXE, [])
qml_exe_files = set()
for o in qml_exe_objs:
    qml_exe_files |= objdeps.get(o, set())
def qml_tests_naming(words_):
    hit = set()
    wset = set(words_)
    for p, ws in names_in.items():
        if ws & wset:
            hit |= users_closure(p)
    return hit

headers_named = collections.defaultdict(set)
for fs_ in objdeps.values():
    for x in fs_:
        if x.endswith((".hpp", ".h")):
            headers_named[os.path.basename(x)].add(x)

# seabass_core and the other libraries: their objects (those no executable is
# linked from) and the sources they were built from
exe_obj_set = {o for os_ in exe_objs.values() for o in os_}
lib_objs = []
for o, ds in objdeps.items():
    if o in exe_obj_set:
        continue
    m = re.search(r"\.dir/(.*)\.o$", o)
    if m:
        lib_objs.append((m.group(1), ds))
def with_includers(keys):
    # an object that includes a changed header stands for its own header too
    keys = set(keys)
    grew = True
    while grew:
        grew = False
        for src, ds in lib_objs:
            if ds & keys:
                b = os.path.splitext(src)[0]
                new = {b + ".hpp", b + ".h"}
                for h in (os.path.basename(b) + ".hpp", os.path.basename(b) + ".h"):
                    new |= headers_named.get(h, set())
                new = {x for x in new if x in headers_named.get(os.path.basename(x), ())}
                if not new <= keys:
                    keys |= new
                    grew = True
    return keys

# files no test names and no test builds from: not run by any test
NOT_TESTED = re.compile(r"^tools/|/examples/|\.dox$")

# ---- map each changed file
selected, why = set(), collections.defaultdict(set)
for f in todo:
    keys = {f}
    if f.endswith((".cpp", ".cc")):
        b = f.rsplit(".", 1)[0]
        keys |= {b + ".hpp", b + ".h"}
        # its header may sit elsewhere (include/<lib>/foo.hpp for src/foo.cpp)
        for h in (stem(f) + ".hpp", stem(f) + ".h"):
            keys |= headers_named.get(h, set())
    if f.endswith((".cpp", ".cc", ".hpp", ".h")):
        keys = with_includers(keys)
    hits = set()
    for n in universe:
        if keys & tinfo[n]["files"] or any(k.startswith(d) for k in keys for d in tinfo[n]["files"] if d.endswith("/")):
            hits.add(n)
    qfiles = set()
    if f in qml_files:
        qfiles = users_closure(f)
    elif keys & qml_exe_files:
        # C++ the QML test executable is built from: the objects that see it, their types by name
        ws = set()
        for o in qml_exe_objs:
            if keys & objdeps.get(o, set()):
                src = next(iter(sorted(x for x in objdeps[o] if x.endswith((".cpp", ".cc")))), None)
                if src:
                    ws.add(camel(stem(src)))
        qfiles = qml_tests_naming(ws)
        if not qfiles and ws:
            qfiles = None   # nothing in QML names it: say so below
    if qfiles is None:
        qfiles = set()
    if f.startswith("src/gui/") and f.endswith((".cpp", ".cc", ".hpp", ".h")) and not qfiles and f not in qml_files:
        # no QML file names a type from it: it may still reach the pages by a
        # context property or a registration under another name
        full("%s is C++ under src/gui that no QML type's name maps to" % f)
    for n in universe:
        ti = tinfo[n]
        if ti["qmlfile"] and (ti["qmlfile"] in qfiles or f == ti["qmlfile"]):
            hits.add(n)
    if not hits and NOT_TESTED.search(f):
        continue
    if not hits:
        full("no test knows %s" % f)
    if len(hits) > len(universe) / 2:
        full("%s reaches %d of %d tests" % (f, len(hits), len(universe)))
    selected |= hits
    for n in hits:
        why[n].add(f)
# the tests that read the source tree: no dependency shows what they scan
for n in lint:
    why[n].add("(lint: always)")
selected |= set(lint)
if not selected:
    print("NONE\tno test names what changed")
    sys.exit(0)
if os.environ.get("VERBOSE") == "1":
    for n in sorted(selected):
        sys.stderr.write("  %s <- %s\n" % (n, ", ".join(sorted(why[n]))))
print("SEL\t" + "\t".join(sorted(selected)))
PY
)

kind=${out%%$'\t'*}
rest=${out#*$'\t'}
# test names are [A-Za-z0-9_.+-]: only the dot and the plus mean something else in a regex
regex_of() { echo "^($(printf '%s\n' "$@" | sed -e 's/[.+]/\\&/g' | paste -sd'|' -))\$"; }
case $kind in
    ERROR)
        echo "affected-tests.sh: $rest" >&2
        exit 2
        ;;
    FULL)
        echo "full quick lane: $rest" >&2
        # ${arr[@]+"${arr[@]}"}: an empty array is an unbound variable to bash 3.2 under set -u
        if [[ $run == 1 ]]; then exec "$here/test-quick.sh" "$build" ${ctestargs[@]+"${ctestargs[@]}"}; fi
        names=()
        while IFS= read -r line; do names+=("$line"); done < <(ctest --test-dir "$build" -N -LE extra_style | sed -n 's/^ *Test *#[0-9]*: //p')
        if [[ $list == 1 ]]; then printf '%s\n' ${names[@]+"${names[@]}"}; else regex_of ${names[@]+"${names[@]}"}; fi
        ;;
    NONE)
        echo "nothing to run: $rest" >&2
        ;;
    SEL)
        IFS=$'\t' read -r -a names <<<"$rest"
        echo "${#names[@]} tests selected" >&2
        if [[ $list == 1 ]]; then printf '%s\n' "${names[@]}"; exit 0; fi
        regex=$(regex_of "${names[@]}")
        if [[ $run == 1 ]]; then exec ctest --test-dir "$build" -R "$regex" ${ctestargs[@]+"${ctestargs[@]}"}; fi
        echo "$regex"
        ;;
    *) echo "affected-tests.sh: unexpected: $out" >&2; exit 1 ;;
esac
