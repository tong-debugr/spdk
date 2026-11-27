#!/usr/bin/env bash
set -euo pipefail
cd /root/spdk

# 1. Ensure 2MB hugepages (512MB)
mkdir -p /dev/hugepages
mountpoint -q /dev/hugepages || mount -t hugetlbfs nodev /dev/hugepages
echo 256 > /sys/kernel/mm/hugepages/hugepages-2048kB/nr_hugepages

export LD_LIBRARY_PATH=/root/spdk/build/lib

# 2. Start nvmf_tgt on core 0 with 128MB hugepage memory
rm -f /var/tmp/spdk.sock
./build/bin/nvmf_tgt -m 0x1 -s 128 -r /var/tmp/spdk.sock > /tmp/nvmf_tgt.log 2>&1 &
TGT_PID=$!
trap 'kill $TGT_PID 2>/dev/null || true; wait $TGT_PID 2>/dev/null || true' EXIT

for _ in $(seq 1 50); do
    [ -S /var/tmp/spdk.sock ] && break
    sleep 0.2
done

# 3. Create 16MB Malloc0 bdev and expose via NVMe-oF TCP on 127.0.0.1:4420
./scripts/rpc.py bdev_malloc_create -b Malloc0 16 512
./scripts/rpc.py nvmf_create_transport -t TCP
./scripts/rpc.py nvmf_create_subsystem nqn.2016-06.io.spdk:cnode1 -a -s SPDK00000000000001 -d SPDK_Controller1
./scripts/rpc.py nvmf_subsystem_add_ns nqn.2016-06.io.spdk:cnode1 Malloc0
./scripts/rpc.py nvmf_subsystem_add_listener nqn.2016-06.io.spdk:cnode1 -t tcp -a 127.0.0.1 -s 4420

# 4. Run examples/nvme/hello_world against the loopback NVMe-oF TCP target
echo "=== Running build/examples/hello_world ==="
./build/examples/hello_world -g -r 'trtype:TCP adrfam:IPv4 traddr:127.0.0.1 trsvcid:4420 subnqn:nqn.2016-06.io.spdk:cnode1'

kill $TGT_PID
wait $TGT_PID || true
trap - EXIT
echo "=== NVMe-oF TCP hello_world PASSED ==="
