#!/bin/bash
# prospect against this strata checkout and against strata at MAIN, built alike: every target and
# test that fails only against this checkout fails the run (one failing against both is listed as
# prospect's, not this checkout's); then churn and dump output identical to MAIN's, at flush
# threads 1 and 2 (the µs column dropped).
# Usage: test/prospect_integration.sh PROSPECT MAIN [OUT]; run from this checkout's root.
# As a job: --ref prospect=../prospect@BRANCH --ref main=main, then "$JOB_REF_PROSPECT" "$JOB_REF_MAIN".
set -u
P=$1 M=$2 OUT=${3:-${JOB_OUT:-.scratch}/prospect}
S=$PWD
mkdir -p "$OUT"
fail=0
# Each shared dependency at the newer of strata's and prospect's pins, as a host that pins both
# does (Xapiand): strata's configure fetches its pins, and one becomes prospect's
# FETCHCONTENT_SOURCE_DIR_<NAME> unless prospect pins a descendant of it.
pin_of() { sed -n "s/^FetchContent_Declare($1 .*GIT_TAG \([0-9a-f]*\).*/\1/p" "$P/CMakeLists.txt" | head -1; }
cfg() {
	cmake -S "$2" -B "$OUT/$1-deps" -G Ninja -DCMAKE_BUILD_TYPE=Release > "$OUT/$1-deps-config.log" 2>&1 || return 1
	local pins=() d n t
	for d in "$OUT/$1-deps"/_deps/*-src; do
		n=$(basename "$d"); n=${n%-src}; t=$(pin_of "$n")
		if [ -n "$t" ] && ! git -C "$d" merge-base --is-ancestor "$t" HEAD 2>/dev/null; then
			git -C "$d" cat-file -e "$t^{commit}" 2>/dev/null || git -C "$d" fetch -q origin "$t" || return 1
			if git -C "$d" merge-base --is-ancestor HEAD "$t"; then echo "$1: $n at prospect's $t"; continue; fi
			echo "$1: $n pins diverge (strata $(git -C "$d" rev-parse HEAD), prospect $t)"; return 1
		fi
		pins+=("-DFETCHCONTENT_SOURCE_DIR_$(printf '%s' "$n" | tr 'a-z-' 'A-Z_')=$d")
	done
	cmake -S "$P" -B "$OUT/$1" -G Ninja -DCMAKE_BUILD_TYPE=Release -DFETCHCONTENT_SOURCE_DIR_STRATA="$2" ${pins[@]+"${pins[@]}"} > "$OUT/$1-config.log" 2>&1
}
# Each arm builds every target (-k 0) and runs prospect's ctest; FAILED lists the targets and tests
# that did not pass. A configure failure ends the run with its first errors.
arm() {
	cfg "$1" "$2" || { echo "prospect configure against $2 failed"; grep -h -m 20 -E "error|Error" "$OUT/$1"-*config.log | head -20; exit 1; }
	ninja -C "$OUT/$1" -j4 -k 0 > "$OUT/$1-build.log" 2>&1
	ctest --test-dir "$OUT/$1" -j4 --timeout 1800 > "$OUT/$1-ctest.log" 2>&1
	{ sed -n 's/^FAILED: \(\[code=[0-9]*\] \)\{0,1\}/build /p' "$OUT/$1-build.log"; sed -n 's/^[[:space:]]*[0-9]* - \(.*\) (.*)$/test \1/p' "$OUT/$1-ctest.log"; } | sort -u > "$OUT/$1.failed"
	echo "$1: $(grep -c . "$OUT/$1.failed") failed, ctest $(grep -h 'tests passed' "$OUT/$1-ctest.log")"
}
arm branch "$S"
arm main "$M"
if [ -s "$OUT/main.failed" ]; then echo "failing against main too (prospect's):"; sed 's/^/  /' "$OUT/main.failed"; fi
if comm -13 "$OUT/main.failed" "$OUT/branch.failed" | grep -q .; then
	echo "FAIL: only against this checkout:"; comm -13 "$OUT/main.failed" "$OUT/branch.failed" | sed 's/^/  /'
	grep -h -m 20 "error:" "$OUT/branch-build.log"; fail=1
fi
# No prospect_engine against MAIN: prospect does not build against strata's main, which no change
# here causes or can show; the churn and dump comparison cannot run.
if [ ! -x "$OUT/main/prospect_engine" ] || [ ! -x "$OUT/branch/prospect_engine" ]; then
	echo "FAIL: no prospect_engine (main: $([ -x "$OUT/main/prospect_engine" ] && echo built || echo none), this checkout: $([ -x "$OUT/branch/prospect_engine" ] && echo built || echo none)); churn and dump not compared"
	grep -h -m 5 "prospect_engine.*error:" "$OUT/main-build.log"
	rm -rf "$OUT/branch" "$OUT/main" "$OUT/branch-deps" "$OUT/main-deps"
	exit 1
fi

python3 "$S/test/prospect_churn_gen.py" plain > "$OUT/churn-plain.ops"
python3 "$S/test/prospect_churn_gen.py" longkey > "$OUT/churn-longkey.ops"
printf '%s\n' '{"query": "w1"}' '{"query": "+w2 +w3"}' '{"query": "w4 w5 -w6"}' '{"query": "\"w7 w8\""}' '{"query": "w9 w10 w11"}' '{"query": "w12 w13 w14 w15"}' > "$OUT/dump-queries.jsonl"
for th in 1 2; do
	for ops in plain longkey; do
		for arm in main branch; do
			d=$OUT/id/$arm-$ops-t$th; e=$OUT/$arm/prospect_engine
			rm -rf "$d"; mkdir -p "$d"
			PROSPECT_THREADS=$th "$e" churn "$d" < "$OUT/churn-$ops.ops" > "$d.out" 2> "$d.err" || { echo "$arm $ops t$th churn rc=$?"; fail=1; }
			cut -f1,3- "$d.out" > "$d.cmp"
			if [ $ops = plain ]; then "$e" dump "$d" < "$OUT/dump-queries.jsonl" > "$d.dump" 2>> "$d.err" || { echo "$arm $ops t$th dump rc=$?"; fail=1; }; fi
			rm -rf "$d"
		done
		for f in cmp dump; do
			a=$OUT/id/main-$ops-t$th.$f b=$OUT/id/branch-$ops-t$th.$f
			[ -f "$a" ] || continue
			if [ -s "$b" ] && cmp -s "$a" "$b"; then echo "t$th $ops $f identical ($(wc -l < "$b" | tr -d ' ') lines)"; else echo "t$th $ops $f DIFFER"; fail=1; fi
		done
	done
done
rm -rf "$OUT/branch" "$OUT/main" "$OUT/branch-deps" "$OUT/main-deps"
[ $fail -eq 0 ] && echo "prospect integration: ok" || echo "prospect integration: FAILED"
exit $fail
