#!/usr/bin/env bash
# Usage: benchmark/build-image.sh [--ref REF] [--tag TAG] [--debug] [--allow-dirty]
#                                 [--sources DIR] [--base IMAGE] [--no-cache]
#
# Builds the benchmark image with Hogan from `git archive` of REF (default
# HEAD) and the harness files from this checkout, then checks it and removes
# it again if a check fails:
#
#   - every tarball matches sources.lock, and RocksDB matches REF's rocksdb.pin;
#   - no compile line of Vinyl, Fellow, xkey, cachetag or Hogan has -O0, -fno-inline,
#     -fstack-protector-all or -DDEBUG (Slash's witness libraries, test
#     drivers and log tool, which the image does not install, are exempt);
#   - without --debug no line has -DHOGAN_DEBUG; with --debug every Hogan
#     object has it and nothing else does;
#   - every RocksDB compile line has -DNDEBUG, libhogan.so links RocksDB
#     statically, exports the hogan_tag_ functions declared by that source and passes
#     scripts/check-build.sh, and no RocksDB package is installed.
#
# The checkout must be clean (no change to a tracked file, nothing untracked
# under benchmark/) unless --allow-dirty is given. A dirty build of HEAD
# builds the working tree's tracked files, through `git stash create`, so the
# image holds what the developer sees. The image's labels and
# /opt/build-info.txt record the Hogan commit, the harness commit, whether
# either was dirty and whether Hogan is a debug build; run.sh copies them
# into every run.
#
# TAG defaults to hogan-bench:<12 hex of the commit>, with -dirty and -debug
# added when they apply. Evidence goes to $BENCH_IMAGES/<tag> (default
# .work/benchmark/images). DOCKER defaults to docker.
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd "$here/.." && pwd)
D=${DOCKER:-docker}
ref=HEAD tag= debug=0 allow_dirty=0 nocache=()
sources=${BENCH_SOURCES:-$repo/.work/benchmark/sources}
base=vinyl-cache-ubuntu-build:latest
while (( $# )); do
    case "$1" in
    --ref) ref=$2; shift ;;
    --tag) tag=$2; shift ;;
    --debug) debug=1 ;;
    --allow-dirty) allow_dirty=1 ;;
    --sources) sources=$2; shift ;;
    --base) base=$2; shift ;;
    --no-cache) nocache=(--no-cache) ;;
    *) sed -n '2,3p' "$0" >&2; exit 2 ;;
    esac
    shift
done

cd "$repo"
commit=$(git rev-parse --verify "$ref^{commit}")
harness_commit=$(git rev-parse HEAD)
changes=$( { git status --porcelain --untracked-files=no; git status --porcelain --untracked-files=all -- benchmark; } | sort -u)
dirty=0
[[ -n "$changes" ]] && dirty=1
if [[ $dirty == 1 && $allow_dirty != 1 ]]; then
    printf 'the checkout has changes; commit them or pass --allow-dirty:\n%s\n' "$changes" >&2
    exit 2
fi
tree=$commit hogan_dirty=0
if [[ $dirty == 1 && "$commit" == "$harness_commit" ]]; then
    snap=$(git stash create)
    if [[ -n "$snap" ]]; then tree=$snap hogan_dirty=1; fi
fi
if [[ -z "$tag" ]]; then
    tag=hogan-bench:${commit:0:12}
    [[ $hogan_dirty == 1 || $dirty == 1 ]] && tag+=-dirty
    [[ $debug == 1 ]] && tag+=-debug
fi
ev=${BENCH_IMAGES:-$repo/.work/benchmark/images}/${tag//[:\/]/_}
rm -rf "$ev"
mkdir -p "$ev"

ctx=$ev/context
mkdir -p "$ctx/sources" "$ctx/harness" "$ctx/hogan-rocksdb/scripts"
trap 'rm -rf "$ctx"' EXIT
git show "$tree:rocksdb.pin" > "$ctx/hogan-rocksdb/rocksdb.pin"
git show "$tree:scripts/build-rocksdb.sh" > "$ctx/hogan-rocksdb/scripts/build-rocksdb.sh"
git show "$tree:scripts/check-build.sh" > "$ctx/hogan-rocksdb/scripts/check-build.sh"
bash "$here/check-sources.sh" "$sources" "$ctx/hogan-rocksdb/rocksdb.pin" | tee "$ev/sources-verify.txt"
while read -r name tarball _; do
    [[ -z "$name" || "$name" == \#* || "$tarball" == - ]] && continue
    cp "$sources/$tarball" "$ctx/sources/"
done < "$here/sources.lock"
git archive --format=tar --prefix=hogan/ "$tree" > "$ctx/hogan.tar"
cp "$here"/{build-deps.sh,build-hogan.sh,driver.go,go.mod,cache-entry.sh,stamp.py,vcl.sh,run.py,analyze.py,host.sh,stop-cache.sh} "$ctx/harness/"
(cd "$here" && sha256sum $(ls | sort)) > "$ev/harness-files.sha256"
info=(
    "image_tag=$tag"
    "hogan_ref=$ref"
    "hogan_commit=$commit"
    "hogan_tree=$tree"
    "hogan_dirty=$hogan_dirty"
    "hogan_debug=$debug"
    "harness_commit=$harness_commit"
    "harness_dirty=$dirty"
    "sources_lock_sha256=$(sha256sum < "$here/sources.lock" | cut -d' ' -f1)"
    "base_image=$base"
    "base_image_id=$($D image inspect "$base" --format '{{.Id}}')"
)
printf '%s\n' "${info[@]}" > "$ctx/build-info.txt"
cp "$ctx/build-info.txt" "$ev/build-info.txt"
printf '%s\n' "$changes" > "$ev/uncommitted-changes.txt"

labels=(--label ai.ephemeral=true)
for kv in "${info[@]:1}"; do labels+=(--label "hogan.bench.$kv"); done
$D build --force-rm ${nocache[@]+"${nocache[@]}"} "${labels[@]}" --build-arg BASE_IMAGE="$base" \
    --build-arg HOGAN_DEBUG="$debug" -t "$tag" -f "$here/Dockerfile" "$ctx" 2>&1 | tee "$ev/docker-build.log"
test "${PIPESTATUS[0]}" = 0

reject() {
    printf 'build rejected: %s\n' "$@" | tee "$ev/rejected.txt" >&2
    $D image rm "$tag" >/dev/null
    exit 1
}
run() { $D run --rm --label ai.ephemeral=true --network none --entrypoint bash "$tag" -c "$1"; }
run 'cat /opt/build-deps.log /opt/build-hogan.log' > "$ev/build.log"
run 'cat /opt/build-info.txt; echo "--- binaries"; cat /opt/binaries.sha256; echo "--- sources"; cat /opt/deps-tarballs.sha256; echo "--- fellow patches"; cat /opt/fellow-patches.sha256; echo "--- packages"; cat /opt/build-packages.txt /opt/driver-version.txt; echo "--- driver and harness"; sha256sum /opt/bin/driver /opt/harness/*' > "$ev/image-contents.txt"
run 'LD_LIBRARY_PATH=/opt/vinyl/lib ldd /opt/vinyl/sbin/vinyld /opt/hogan-static/libhogan.so /opt/hogan-static/libvmod_hogan.so /opt/fellow/libvmod_slash.so /opt/xkey/libvmod_xkey.so /opt/cachetag/libvmod_cachetag.so' > "$ev/linkage.txt"
$D image inspect "$base" "$tag" --format '{{.RepoTags}} {{.Id}} {{.Config.Labels}}' > "$ev/images.txt"

grep -E '(^| )(gcc|cc|libtool: compile:)( |$)' "$ev/build.log" > "$ev/compile-lines.txt" || true
# Slash builds witness libraries, test drivers and the fellow_log_dbg tool
# with -DDEBUG (marked by -DBUDDY_WITNESS, -DTEST_DRIVER or their object
# names); the image does not install them.
grep -E '(^| )-DDEBUG( |$)' "$ev/compile-lines.txt" | grep -vE -- '-DBUDDY_WITNESS|-DTEST_DRIVER|fellow_log_dbg' > "$ev/debug-lines.txt" || true
grep -E -- '-DHOGAN_DEBUG' "$ev/compile-lines.txt" > "$ev/hogan-debug-lines.txt" || true
# -fstack-protector-all on one component only would handicap it against the
# others, which all keep the compiler's default.
if grep -E '(^| )-O0( |$)|-fno-inline( |$)|-fstack-protector-all' "$ev/compile-lines.txt" > "$ev/unoptimised-lines.txt" || [[ -s "$ev/debug-lines.txt" ]]; then
    reject "unoptimised or debug compile lines; see $ev/unoptimised-lines.txt and $ev/debug-lines.txt"
fi
hl=$(grep -cF -- '-c -o /opt/hogan-static/' "$ev/compile-lines.txt" || true)
dl=$(wc -l < "$ev/hogan-debug-lines.txt" | tr -d ' ')
other=$(grep -vcF -- '-c -o /opt/hogan-static/' "$ev/hogan-debug-lines.txt" || true)
printf 'hogan object compile lines: %s, with -DHOGAN_DEBUG: %s, other lines with it: %s, debug build requested: %s\n' \
    "$hl" "$dl" "$other" "$debug" | tee "$ev/hogan-debug-check.txt"
if [[ $debug == 0 && $dl != 0 ]]; then reject "-DHOGAN_DEBUG in a build without --debug; see $ev/hogan-debug-lines.txt"; fi
if [[ $debug == 1 && ( $hl == 0 || $dl != "$hl" || $other != 0 ) ]]; then reject "--debug: not every Hogan object, or not only Hogan objects, has -DHOGAN_DEBUG"; fi
printf 'compile lines: %s, -O2 lines: %s, -O0/-fno-inline/debug/-fstack-protector-all lines: 0, hogan lines: %s, xkey lines: %s\n' \
    "$(wc -l < "$ev/compile-lines.txt" | tr -d ' ')" "$(grep -c -- '-O2' "$ev/compile-lines.txt")" \
    "$(grep -c 'hogan' "$ev/compile-lines.txt")" "$(grep -c 'xkey' "$ev/compile-lines.txt")" | tee "$ev/optimisation-check.txt"

# RocksDB compiles with g++ through its own Makefile, whose lines the check
# above does not see; build-rocksdb.sh keeps them in the directory it prints.
rdir=$(run 'cat /opt/hogan-static.rocksdb')
run "cat $rdir/build.log" > "$ev/rocksdb-build.log"
run "cat $rdir/build-info.txt /opt/rocksdb-static.log" > "$ev/rocksdb-build-info.txt"
grep -E '(^|&& )(g\+\+|c\+\+|gcc|cc) .* -c ' "$ev/rocksdb-build.log" > "$ev/rocksdb-compile-lines.txt" || true
rc_lines=$(wc -l < "$ev/rocksdb-compile-lines.txt" | tr -d ' ')
{
    printf 'rocksdb compile lines: %s\n' "$rc_lines"
    for f in -DNDEBUG -O2 -g -fno-omit-frame-pointer -msse4.2 -mpclmul -fPIC -O0 -fno-inline; do
        printf '  lines with %s: %s\n' "$f" "$(grep -cF -- " $f" "$ev/rocksdb-compile-lines.txt")"
    done
} > "$ev/rocksdb-compile-check.txt"
cat "$ev/rocksdb-compile-check.txt"
$D run --rm -i --label ai.ephemeral=true --network none --entrypoint bash "$tag" -s "$rdir" \
    < "$here/inspect-static.sh" > "$ev/static-inspection.txt" 2>&1
cat "$ev/static-inspection.txt"
bad=()
grep -qx 'check-build exit: 0' "$ev/static-inspection.txt" || bad+=("check-build.sh failed")
grep -qx 'dynamic hogan_tag_ exports match map: yes' "$ev/static-inspection.txt" || bad+=("hogan_tag_* exports do not match the source map")
grep -qx 'NEEDED librocksdb: 0' "$ev/static-inspection.txt" || bad+=("libhogan.so needs a shared RocksDB")
grep -qx 'rocksdb packages: 0' "$ev/static-inspection.txt" || bad+=("a RocksDB package is installed")
grep -qx 'libsnappy1v5 installed: 1' "$ev/static-inspection.txt" || bad+=("libsnappy1v5 missing")
[[ "$rc_lines" -gt 0 && "$(grep -cF -- ' -DNDEBUG' "$ev/rocksdb-compile-lines.txt")" == "$rc_lines" ]] || bad+=("not every RocksDB compile line has -DNDEBUG")
if (( ${#bad[@]} )); then reject "${bad[@]}"; fi
$D image inspect "$tag" --format '{{.Id}}' > "$ev/image-id.txt"
echo "build accepted: $tag $(cat "$ev/image-id.txt")"
