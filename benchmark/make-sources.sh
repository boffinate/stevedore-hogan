#!/usr/bin/env bash
# Usage: benchmark/make-sources.sh [sources directory]
#
# Writes the third-party tarballs listed in sources.lock into the sources
# directory (default: $BENCH_SOURCES, or .work/benchmark/sources in this
# checkout), then checks them with check-sources.sh. Existing tarballs are
# left alone, so the directory can be filled in parts.
#
# Each git source is packed from a local checkout that already holds the
# locked commit; nothing is fetched. The checkouts default to siblings of
# this repository and can be named in the environment:
#
#   VINYL_CHECKOUT            vinyl-cache, with its vtest2 submodule checked out
#   SLASH_CHECKOUT            slash
#   CACHETAG_CHECKOUT         libvmod-cachetag
#   VARNISH_MODULES_CHECKOUT  varnish-modules
#
# The tarballs are made in a container from BASE_IMAGE (default
# vinyl-cache-ubuntu-build:latest), so the same git, tar and gzip produce
# the same bytes on any host: "git archive --format=tar --prefix=<name>/
# <commit> | gzip -n". The Vinyl tarball is the Vinyl archive with the
# vtest2 archive (prefix vinyl/bin/vinyltest/vtest2/) appended by GNU tar
# --concatenate, compressed with gzip -9 -n.
#
# RocksDB is the release tarball named in rocksdb.pin. It is copied from
# HOGAN_DISTFILES (default .work/distfiles, where scripts/build-rocksdb.sh
# keeps it); if it is not there, the script says where to download it.
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd "$here/.." && pwd)
out=${1:-${BENCH_SOURCES:-$repo/.work/benchmark/sources}}
D=${DOCKER:-docker}
base=${BASE_IMAGE:-vinyl-cache-ubuntu-build:latest}
mkdir -p "$out"
out=$(cd "$out" && pwd)

lock() { awk -v n="$1" -v f="$2" '$1 == n {print $f}' "$here/sources.lock"; }

checkout() {
    local var=$1 default=$2 dir
    dir=${!var:-$repo/../$default}
    [[ -d "$dir" ]] || { echo "make-sources: $dir not found; set $var to a $default checkout" >&2; exit 2; }
    (cd "$dir" && pwd)
}

need() { [[ ! -e "$out/$(lock "$1" 2)" ]]; }

args=() packs=()
if need vinyl; then
    args+=(-v "$(checkout VINYL_CHECKOUT vinyl-cache):/co/vinyl:ro")
    packs+=("vinyl $(lock vinyl 2) $(lock vinyl 4) $(lock vtest2 4)")
fi
for s in slash:SLASH_CHECKOUT:slash cachetag:CACHETAG_CHECKOUT:libvmod-cachetag \
    varnish-modules:VARNISH_MODULES_CHECKOUT:varnish-modules; do
    IFS=: read -r name var dir <<< "$s"
    if need "$name"; then
        args+=(-v "$(checkout "$var" "$dir"):/co/$name:ro")
        packs+=("$name $(lock "$name" 2) $(lock "$name" 4)")
    fi
done

if (( ${#packs[@]} )); then
    printf '%s\n' "${packs[@]}" > "$out/.packs"
    $D run --rm --label ai.ephemeral=true --network none ${args[@]+"${args[@]}"} -v "$out:/out" \
        -e OWNER="$(id -u):$(id -g)" "$base" bash -euo pipefail -c '
g() { git -c safe.directory="*" "$@"; }
while read -r name tarball commit sub; do
    t=/tmp/$name.tar
    g -C "/co/$name" cat-file -e "$commit^{commit}" || { echo "make-sources: $name checkout lacks $commit" >&2; exit 1; }
    if [[ $name == vinyl ]]; then
        g -C /co/vinyl archive --format=tar --prefix=vinyl/ "$commit" > "$t"
        g -C /co/vinyl/bin/vinyltest/vtest2 cat-file -e "$sub^{commit}" ||
            { echo "make-sources: the vtest2 submodule lacks $sub" >&2; exit 1; }
        g -C /co/vinyl/bin/vinyltest/vtest2 archive --format=tar --prefix=vinyl/bin/vinyltest/vtest2/ "$sub" > /tmp/vtest2.tar
        tar --concatenate -f "$t" /tmp/vtest2.tar
        gzip -9 -n < "$t" > "/out/$tarball.part"
    else
        g -C "/co/$name" archive --format=tar --prefix="$name/" "$commit" > "$t"
        gzip -n < "$t" > "/out/$tarball.part"
    fi
    mv "/out/$tarball.part" "/out/$tarball"
    chown "$OWNER" "/out/$tarball"
    echo "made $tarball"
done < /out/.packs
'
    rm -f "$out/.packs"
fi

rocks=$(lock rocksdb 2)
if [[ ! -e "$out/$rocks" ]]; then
    dist=${HOGAN_DISTFILES:-$repo/.work/distfiles}
    if [[ -f "$dist/$rocks" ]]; then
        cp "$dist/$rocks" "$out/$rocks"
        echo "copied $rocks from $dist"
    else
        . "$repo/rocksdb.pin"
        echo "make-sources: $rocks is missing. Download $ROCKSDB_URL as $out/$rocks" >&2
        exit 2
    fi
fi
exec bash "$here/check-sources.sh" "$out"
