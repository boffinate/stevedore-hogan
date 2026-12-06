#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause
# Report the allocator classes used by the documented Docker build.
set -eu
HOGAN_DIR=$(cd "$(dirname "$0")/.." && pwd)
IMAGE=${HOGAN_IMAGE:-hogan-build:latest}
exec docker run --rm --label ai.ephemeral=true \
    -v "$HOGAN_DIR:/hogan" -w /hogan "$IMAGE" sh -eu -c '
D=$(mktemp -d)
trap "rm -rf $D" EXIT
cat > "$D/layout.c" <<"C"
#include <stdio.h>
#include <jemalloc/jemalloc.h>
int main(void) {
    const size_t sizes[] = {48, 56, 72, 80, 48+27, 56+27, 48+38, 56+38, 48+57, 56+57};
    puts("requested_bytes allocated_bytes");
    for (unsigned i = 0; i < sizeof sizes / sizeof sizes[0]; i++)
        printf("%zu %zu\n", sizes[i], nallocx(sizes[i], 0));
    return 0;
}
C
cc -Wall -Wextra -Werror "$D/layout.c" -ljemalloc -o "$D/layout"
ldd .work/vinyl-prefix/sbin/vinyld | grep jemalloc
"$D/layout"
'
