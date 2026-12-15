#!/bin/bash
# A5 (docs/perf/parallel-ingest.md): test/group/ingest_bench.cc built against two strata commits
# with one prospect and one set of dependencies, then timed in interleaved A B A B rounds, so A
# against A is the noise floor.
#   test/group/ingest_bench.sh build PROSPECT BASE OUT   from this checkout's root (B is HEAD,
#     A is the BASE checkout's HEAD); sources are copied by commit, so a rebuild is incremental
#     (PROSPECT and BASE "-": OUT already holds the sources, as `vm` ships them)
#   test/group/ingest_bench.sh run OUT NDJSON DOCS ROUNDS "THREADS..." [PER_GROUP [PER_ENTRY [COMMIT_EVERY]]]
#   test/group/ingest_bench.sh vm "VMCTL" OUT build | run NDJSON ...   the same inside a Linux VM:
#     VMCTL start|stop|status|ssh CMD (as ~/.scratch/vm-document-gate/vm.sh linux); the sources
#     go from OUT to ~/spi-a5 in the VM, a corpus to ~/spi-a5/corpora; a VM it started it stops
#   test/group/ingest_bench.sh profile OUT NDJSON DOCS THREADS SIDE FILE   macOS `sample` of one
#     run (1 ms interval) into FILE
# On Linux each run is pinned to THREADS + 1 CPUs (the workers and the main thread).
# test/group/ingest_bench_summary.py ROWS makes the perf doc's table from a run's rows.
set -eu
mode=$1
if [ "$mode" = vm ]; then
	vmctl=$2 OUT=$3 R='~/spi-a5' step=$4; shift 4
	started=
	if [ "$($vmctl status)" != running ]; then $vmctl start; started=1; trap '$vmctl stop' EXIT; fi
	$vmctl ssh "nproc; free -g | head -2; uname -srm"
	if [ "$step" = build ]; then
		tar -C "$OUT" -cf - src-a src-b prospect src-a.commit src-b.commit prospect.commit | $vmctl ssh "rm -rf $R/src-a $R/src-b $R/prospect && mkdir -p $R && tar -x -C $R"
		$vmctl ssh "cd $R/src-b && bash test/group/ingest_bench.sh build - - $R"
	else
		corpus=$1; shift
		name=$(basename "$corpus")
		$vmctl ssh "test -s $R/corpora/$name" || { $vmctl ssh "mkdir -p $R/corpora"; $vmctl ssh "cat > $R/corpora/$name" < "$corpus"; }
		$vmctl ssh "bash $R/src-b/test/group/ingest_bench.sh run $R $R/corpora/$name $*"
	fi
	exit 0
fi
if [ "$mode" = profile ]; then
	OUT=$2 corpus=$3 docs=$4 t=$5 side=$6 file=$7
	"$OUT/$side/group_ingest_bench" "$corpus" "$docs" "$t" 1 100 1000 "$side-profile" &
	pid=$!
	sample "$pid" 30 1 -mayDie -file "$file" > /dev/null 2>&1 || true
	wait "$pid"
	exit 0
fi
if [ "$mode" = build ]; then
	P=$2 A=$3 OUT=$4 S=$PWD
	if [ "$P" != - ]; then P=$(cd "$P" && pwd) A=$(cd "$A" && pwd); fi
	mkdir -p "$OUT" && OUT=$(cd "$OUT" && pwd)
	copy() {  # repo dest: the repo's HEAD at dest, once per commit ("-": already there)
		if [ "$1" = - ]; then cat "$2.commit"; return; fi
		local c; c=$(git -C "$1" rev-parse HEAD)
		if [ "$(cat "$2.commit" 2>/dev/null)" != "$c" ]; then
			rm -rf "$2" && mkdir -p "$2" && git -C "$1" archive "$c" | tar -x -C "$2" && echo "$c" > "$2.commit"
		fi
		echo "$c"
	}
	sb=$S; [ "$P" = - ] && sb=-
	cb=$(copy "$sb" "$OUT/src-b") ca=$(copy "$A" "$OUT/src-a") cp=$(copy "$P" "$OUT/prospect")
	echo "A strata $ca, B strata $cb, prospect $cp"
	pin_of() { sed -n "s/^FetchContent_Declare($1 .*GIT_TAG \([0-9a-f]*\).*/\1/p" "$OUT/prospect/CMakeLists.txt" | head -1; }
	if [ ! -f "$OUT/deps.done" ] || [ "$(cat "$OUT/deps.done")" != "$cb" ]; then
		cmake -S "$OUT/src-b" -B "$OUT/deps" -G Ninja -DCMAKE_BUILD_TYPE=Release > "$OUT/deps-config.log" 2>&1 || { echo "strata's configure failed"; tail -20 "$OUT/deps-config.log"; exit 1; }
		echo "$cb" > "$OUT/deps.done"
	fi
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
	for side in a b; do
		mkdir -p "$OUT/proj-$side"
		cat > "$OUT/proj-$side/CMakeLists.txt" <<CM
cmake_minimum_required(VERSION 3.18)
project(group_ingest_bench LANGUAGES C CXX)
add_subdirectory("$OUT/prospect" prospect)
add_executable(group_ingest_bench "$OUT/src-b/test/group/ingest_bench.cc")
target_link_libraries(group_ingest_bench PRIVATE prospect::prospect strata::group faultlab::faultlab)
CM
		cmake -S "$OUT/proj-$side" -B "$OUT/$side" -G Ninja -DCMAKE_BUILD_TYPE=Release \
			-DFETCHCONTENT_SOURCE_DIR_STRATA="$OUT/src-$side" ${pins[@]+"${pins[@]}"} > "$OUT/$side-config.log" 2>&1 || { echo "$side: configure failed"; tail -20 "$OUT/$side-config.log"; exit 1; }
		cmake --build "$OUT/$side" -j4 --target group_ingest_bench > "$OUT/$side-build.log" 2>&1 || { echo "$side: build failed"; grep -m 20 -E "error" "$OUT/$side-build.log"; exit 1; }
		file "$OUT/$side/group_ingest_bench"
	done
	exit 0
fi
OUT=$2 corpus=$3 docs=$4 rounds=$5 threads=$6 per_group=${7:-1} per_entry=${8:-100} every=${9:-1000}
echo "A strata $(cat "$OUT/src-a.commit"), B strata $(cat "$OUT/src-b.commit"), prospect $(cat "$OUT/prospect.commit"); $(uname -srm); $(date -u +%FT%TZ)"
for r in $(seq "$rounds"); do
	for t in $threads; do
		pin=
		if command -v taskset > /dev/null; then pin="taskset -c 0-$t"; fi
		for side in a b a b; do
			$pin "$OUT/$side/group_ingest_bench" "$corpus" "$docs" "$t" "$per_group" "$per_entry" "$every" "$side-r$r"
		done
	done
done
