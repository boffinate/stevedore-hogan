#!/bin/sh
# Keep plotting dependencies inside a disposable image, like the workload builds.
set -eu
D=${DOCKER:-docker}
here=$(cd "$(dirname "$0")" && pwd)
runs=$(cd "${1:?run evidence directory}" && pwd)
mkdir -p "${2:?output directory}"
out=$(cd "$2" && pwd)
tag=hogan-comparison-plot:run-$$
printf 'FROM python:3.12-slim\nLABEL ai.ephemeral=true\nRUN apt-get update && apt-get install -y --no-install-recommends fonts-liberation && rm -rf /var/lib/apt/lists/*\nRUN pip install --no-cache-dir matplotlib==3.9.2\n' |
    $D build -q --label ai.ephemeral=true -t "$tag" - >/dev/null
id=$($D image inspect -f '{{.Id}}' "$tag")
trap '$D rmi "$tag" >/dev/null' EXIT
if [ "${3:-xkey}" = memory ]; then
    $D run --rm --label ai.ephemeral=true --network none -v "$here:/harness:ro" -v "$runs:/runs:ro" -v "$out:/out" \
        "$id" python -I /harness/memory-report.py /runs /out
elif [ "${3:-xkey}" = bodies ]; then
    $D run --rm --label ai.ephemeral=true --network none -v "$here:/harness:ro" -v "$runs:/runs:ro" -v "$out:/out" \
        "$id" python -I /harness/comparison-report.py --bodies --vinyl "${4:-xkey}" /runs /out
elif [ "${3:-xkey}" = readme ]; then
    $D run --rm --label ai.ephemeral=true --network none -v "$here:/harness:ro" -v "$runs:/runs:ro" -v "$out:/out" \
        "$id" python -I /harness/comparison-report.py --readme --vinyl "${4:-xkey}" /runs /out
else
    $D run --rm --label ai.ephemeral=true --network none -v "$here:/harness:ro" -v "$runs:/runs:ro" -v "$out:/out" \
        "$id" python -I /harness/comparison-report.py --vinyl "${3:-xkey}" /runs /out
fi
