#!/bin/sh
# Download the real-world datasets used by the benchmarks (and by the 2026
# experimental review of float-to-string algorithms): canada.txt (GeoJSON
# coordinates of Canada's border) and mesh.txt (values from a 3D mesh), from
# Daniel Lemire's simple_fastfloat_benchmark repository.
set -e
mkdir -p data
for f in canada.txt mesh.txt; do
  curl -sSL -o "data/$f" "https://raw.githubusercontent.com/lemire/simple_fastfloat_benchmark/master/data/$f"
  echo "data/$f: $(wc -l < "data/$f") lines"
done
