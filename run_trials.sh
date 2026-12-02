#!/bin/bash
# run_trials.sh -- CS430 CURE Project, Phase 2
#
# Builds iobench and spawnbench, runs every experiment, and saves the raw
# results as CSV files in results/ for the charts.
#
# Run it:                 ./run_trials.sh
# Also cold-cache runs:   sudo COLD=1 ./run_trials.sh
#
# Change the experiment without editing the file, for example:
#   TRIALS=10 SIZES="1 10 100 1000" ./run_trials.sh
#
# Note: a 1000 MB run needs about 2 GB of free disk space in the VM.

set -e
cd "$(dirname "$0")"

TRIALS=${TRIALS:-5}                       # timed trials per method
SIZES=${SIZES:-"1 10 100"}                # file sizes in MB
BUFS=${BUFS:-"64 512 4096 65536"}         # chunk sizes in bytes
SPAWNS=${SPAWNS:-1000}                    # processes started per trial
MEMS=${MEMS:-"0 64 256 1024"}             # extra parent memory in MB
COLD=${COLD:-0}                           # 1 = also run cold-cache tests

echo "== Building"
gcc -O2 -Wall -Wextra -o iobench    iobench.c
gcc -O2 -Wall -Wextra -o spawnbench spawnbench.c

mkdir -p results
IO=results/io_results.csv
SP=results/spawn_results.csv
rm -f "$IO" "$SP"

{
    echo "date:    $(date)"
    echo "kernel:  $(uname -r)"
    echo "os:      $(grep PRETTY_NAME /etc/os-release | cut -d= -f2 | tr -d '\"')"
    echo "cpu:     $(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2 | sed 's/^ //')"
    echo "cores:   $(nproc)"
    echo "memory:  $(free -h | awk '/Mem:/ {print $2}')"
    echo "gcc:     $(gcc --version | head -1)"
    echo "trials=$TRIALS sizes=\"$SIZES\" bufs=\"$BUFS\" spawns=$SPAWNS mems=\"$MEMS\" cold=$COLD"
} > results/system_info.txt
echo "== Machine details saved to results/system_info.txt"

echo
echo "== Experiment 1: file I/O (warm cache)"
for s in $SIZES; do
    # mmap and sendfile don't use a chunk size, so run them once per file size
    ./iobench -s "$s" -m mmap,sendfile -t "$TRIALS" -o "$IO"
    for b in $BUFS; do
        ./iobench -s "$s" -b "$b" -m unbuf,buf -t "$TRIALS" -o "$IO"
    done
    echo
done

if [ "$COLD" = "1" ]; then
    echo "== Experiment 1b: file I/O (cold cache, 4096-byte chunks)"
    for s in $SIZES; do
        ./iobench -s "$s" -b 4096 -t "$TRIALS" -o "$IO" -c
        echo
    done
fi

echo "== Experiment 2: process creation"
for m in $MEMS; do
    ./spawnbench -n "$SPAWNS" -m "$m" -t "$TRIALS" -o "$SP"
    echo
done

# If run with sudo, hand the results back to the normal user
if [ -n "$SUDO_USER" ]; then
    chown -R "$SUDO_USER": results iobench spawnbench
fi

echo "== Done. Raw data:"
echo "   $IO     ($(($(wc -l < "$IO") - 1)) rows)"
echo "   $SP  ($(($(wc -l < "$SP") - 1)) rows)"
