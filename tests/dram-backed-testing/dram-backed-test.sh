#!/usr/bin/env bash
set -euo pipefail

MP="/mnt/lustre"
WORK="${MP}/dram_check"
LOG="${WORK}/dram_workload_$(date +%Y%m%d_%H%M%S).log"
ERR_PAT='DRAM_ALLOC:|CXL_ALLOC:|LustreError|LBUG|ASSERT|BUG:|WARNING:'

check_errors() {
  if dmesg -T | grep -E "${ERR_PAT}" >/dev/null; then
    dmesg -T | grep -E "${ERR_PAT}" | tail -n 50
    echo "KERNEL ERROR DETECTED; stopping."
    exit 1
  fi
}

sudo dmesg -C
mkdir -p "${WORK}"
cd "${WORK}"

# 1) Directory creation patterns
mkdir -p a/b/c/d
check_errors
for i in $(seq 1 100); do mkdir -p "dir_${i}"; done
check_errors

# 2) File creation + metadata ops
for i in $(seq 1 250); do touch "f_${i}"; done
# Create remaining files to satisfy rename loop
for i in $(seq 251 1000); do touch "f_${i}"; done
check_errors
for i in $(seq 1 1000); do mv "f_${i}" "g_${i}"; done
check_errors

# 3) Small IO sanity
echo test > file1
cat file1 > /dev/null
dd if=/dev/urandom of=rnd bs=4K count=256 status=none
check_errors

# 4) Cleanup
rm -f g_* f_* file1 rnd
rm -rf a dir_*
check_errors

# Logging
dmesg -T | grep -E "${ERR_PAT}" | tee -a "${LOG}" || true
dmesg -T | tail -n 300 | tee -a "${LOG}"
echo "Workload complete; log saved to ${LOG}"
