#!/usr/bin/env bash
# C6's ext4 rows (docs/design/refound.md) in strata's Linux gate VM (document-gate's image, as
# bench/hybrid/vm.sh; never Detent's VMs), from a checkout:
#   vm.sh build              this checkout synced in, refound_cost built (incremental: ~/rfbuild stays)
#   vm.sh run COUNT [MODE]   built as above, the VM's configuration and fsync latency printed, then
#                            `refound_cost COUNT serial MODE` and `... batched MODE` (MODE full)
# The VM starts at the beginning and stops on every exit; one already running is refused (exit 75).
set -euo pipefail
V=${REFOUND_VM:-$HOME/.scratch/vm-document-gate/vm.sh}
here=$(cd "$(dirname "$0")" && pwd); root=$(cd "$here/../.." && pwd)
case ${1:-} in
build) ;;
run) [ -n "${2:-}" ] || { echo "usage: vm.sh build | run COUNT [full|plain]" >&2; exit 2; } ;;
*) echo "usage: vm.sh build | run COUNT [full|plain]" >&2; exit 2 ;;
esac
vm() { "$V" linux ssh "$@"; }
[ "$("$V" linux status)" = running ] && { echo "the Linux VM is already running: someone's, or a leftover to stop by hand" >&2; exit 75; }
bye() { trap - EXIT TERM INT; "$V" linux stop; }
trap bye EXIT
trap 'exit 143' TERM INT
CPUS=8 MEM=16384 "$V" linux start
echo "vm: qemu-system-x86_64 -accel hvf -cpu host, 8 vCPU, 16 GiB, virtio disk cache=none discard=unmap detect-zeroes=unmap"
vm 'uname -sr; nproc; free -g | head -2; findmnt -no SOURCE,FSTYPE,OPTIONS /; df -h / | tail -1'
git -C "$root" archive --prefix=rfsrc/ HEAD | vm 'rm -rf ~/rfsrc && tar -xf - -C ~'
# The build's errors print and fail the run (a pipe into tail would hide both).
vm 'set -e; cmake -S ~/rfsrc -B ~/rfbuild -G Ninja -DCMAKE_BUILD_TYPE=Release >~/rfbuild.log 2>&1 || { tail -40 ~/rfbuild.log; exit 1; }
ninja -C ~/rfbuild refound_cost >>~/rfbuild.log 2>&1 || { grep -E -A12 "^FAILED|error:" ~/rfbuild.log | head -80; exit 1; }
tail -1 ~/rfbuild.log'
[ "$1" = build ] && exit 0
count=$2; mode=${3:-full}
# fsync latency on the run's file system: 200 4 KiB overwrites, each fsync'd.
vm 'python3 - <<"EOF"
import os, time
p = os.path.expanduser("~/fsync-probe")
fd = os.open(p, os.O_WRONLY | os.O_CREAT, 0o644)
block, t = b"x" * 4096, []
for i in range(200):
    os.pwrite(fd, block, 0)
    s = time.perf_counter(); os.fsync(fd); t.append(time.perf_counter() - s)
os.close(fd); os.unlink(p); t.sort()
print(f"vm fsync 4 KiB: median {t[100]*1e3:.3f} ms, p90 {t[180]*1e3:.3f} ms, p99 {t[198]*1e3:.3f} ms (200)")
EOF'
# One command per line: set -e stops at the first failure (inside an && list it would not).
vm "set -e; rm -rf ~/rfrun; mkdir ~/rfrun; cd ~/rfrun
~/rfbuild/refound_cost $count serial $mode
~/rfbuild/refound_cost $count batched $mode
cd; rm -rf ~/rfrun"
