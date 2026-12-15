#!/bin/bash
# Builds test/prospect_parallel_ingest.cc against prospect and this checkout into OUT; with `tsan`,
# under ThreadSanitizer. Each shared dependency is at the newer of strata's and prospect's pins, as
# prospect_integration.sh builds prospect_engine.
# Usage: test/prospect_parallel_ingest.sh PROSPECT OUT [tsan]; run from this checkout's root. Then
# OUT/prospect_parallel_ingest runs the cases, and `test/parallel_ingest_mutants.py OUT NAME`
# rebuilds them under a mutant of this checkout.
set -u
P=$(cd "$1" && pwd) OUT=$2 S=$PWD
mkdir -p "$OUT/src" && OUT=$(cd "$OUT" && pwd)
flags=
if [ "${3:-}" = tsan ]; then flags="-fsanitize=thread -fno-omit-frame-pointer"; fi
pin_of() { sed -n "s/^FetchContent_Declare($1 .*GIT_TAG \([0-9a-f]*\).*/\1/p" "$P/CMakeLists.txt" | head -1; }
cmake -S "$S" -B "$OUT/deps" -G Ninja -DCMAKE_BUILD_TYPE=Release > "$OUT/deps-config.log" 2>&1 || { echo "strata's configure failed"; tail -20 "$OUT/deps-config.log"; exit 1; }
pins=()
for d in "$OUT/deps"/_deps/*-src; do
	n=$(basename "$d"); n=${n%-src}; t=$(pin_of "$n")
	if [ -n "$t" ] && ! git -C "$d" merge-base --is-ancestor "$t" HEAD 2>/dev/null; then
		git -C "$d" cat-file -e "$t^{commit}" 2>/dev/null || git -C "$d" fetch -q origin "$t" || exit 1
		if git -C "$d" merge-base --is-ancestor HEAD "$t"; then continue; fi  # prospect's, newer
		echo "$n pins diverge (strata $(git -C "$d" rev-parse HEAD), prospect $t)"; exit 1
	fi
	pins+=("-DFETCHCONTENT_SOURCE_DIR_$(printf '%s' "$n" | tr 'a-z-' 'A-Z_')=$d")
done
cat > "$OUT/src/CMakeLists.txt" <<CM
cmake_minimum_required(VERSION 3.18)
project(prospect_parallel_ingest LANGUAGES C CXX)
add_subdirectory("$P" prospect)
add_executable(prospect_parallel_ingest "$S/test/prospect_parallel_ingest.cc")
target_link_libraries(prospect_parallel_ingest PRIVATE prospect::prospect faultlab::faultlab)
CM
cmake -S "$OUT/src" -B "$OUT" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_CXX_FLAGS="$flags" -DCMAKE_EXE_LINKER_FLAGS="$flags" \
	-DFETCHCONTENT_SOURCE_DIR_STRATA="$S" ${pins[@]+"${pins[@]}"} > "$OUT/config.log" 2>&1 || { echo "configure failed"; tail -20 "$OUT/config.log"; exit 1; }
cmake --build "$OUT" -j4 --target prospect_parallel_ingest > "$OUT/build.log" 2>&1 || { echo "build failed"; grep -m 20 -E "error:" "$OUT/build.log"; exit 1; }
