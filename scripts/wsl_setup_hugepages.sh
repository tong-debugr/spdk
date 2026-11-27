#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
set -euo pipefail

if (( EUID != 0 )); then
    exec sudo -- "$0" "$@"
fi

mount_dir=/dev/hugepages
count_file=/sys/kernel/mm/hugepages/hugepages-2048kB/nr_hugepages

mkdir -p "$mount_dir"
if ! mountpoint -q "$mount_dir"; then
    mount -t hugetlbfs -o pagesize=2M nodev "$mount_dir"
fi
if [[ $(findmnt --noheadings --output FSTYPE --mountpoint "$mount_dir") != hugetlbfs ]]; then
    printf '%s must be mounted as hugetlbfs\n' "$mount_dir" >&2
    exit 1
fi

if [[ $(<"$count_file") != 256 ]]; then
    printf '256\n' > "$count_file"
fi
if [[ $(<"$count_file") != 256 ]]; then
    printf 'Expected 256 2 MiB hugepages, found %s\n' "$(<"$count_file")" >&2
    exit 1
fi
printf 'Ready: 256 x 2 MiB hugepages at %s\n' "$mount_dir"
