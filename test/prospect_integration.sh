#!/bin/bash
# prospect against this strata checkout: prospect's ctest, then churn and dump output identical to
# prospect on strata at MAIN, at flush threads 1 and 2 (the µs column dropped).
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
# A failed build prints its first errors: the logs stay under OUT.
failed() { echo "prospect build against $2 failed"; grep -h -m 20 -E "error:|Error" "$OUT/$1"-*.log | head -20; exit 1; }
cfg branch "$S" && ninja -C "$OUT/branch" -j4 > "$OUT/branch-build.log" 2>&1 || failed branch "$S"
cfg main "$M" && ninja -C "$OUT/main" -j4 prospect_engine > "$OUT/main-build.log" 2>&1 || failed main "$M"
if ctest --test-dir "$OUT/branch" --output-on-failure -j4 --timeout 1800 > "$OUT/ctest.log" 2>&1; then echo "ctest: $(grep 'tests passed' "$OUT/ctest.log")"; else echo "ctest FAILED: $(grep 'tests passed\|tests failed' "$OUT/ctest.log")"; fail=1; fi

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
