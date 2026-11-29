set -ex
export LD_LIBRARY_PATH=$LD_LIBRARY_PATH:/usr/local/lib64/:/usr/local/lib

# Benchmark scripts covering the four client/server RDMA+GDR modes. Adapt the
# machine-specific parameters to your environment before running:
#   --rdma_device: local RDMA NIC name (e.g. mlx5_3)
#   --gpu_index:   local GPU index (e.g. 3)
#   --port / --servers: server port, must match between the two scripts
# Notes:
#   - On non-GDR ends, --rdma_recv_block_type=huge reduces the number of RDMA
#     WRITEs per message (the default 8KB block forces ~16K writes per 128MB
#     attachment); GDR ends advertise a 512KB block automatically.
#   - With large attachments on a non-GDR server, enlarge
#     --rdma_memory_pool_max_regions (default 3 caps the host pool at 3GB;
#     exhaustion fails PostRecv and disconnects the connections).
#   - Start ONE server below (the script holds both the GDR-on and GDR-off
#     configs; switch by comment), then run run_client.sh.

# gdr open
./server --port=8003 --max_body_size=2147483648 --socket_max_unwritten_bytes=2147483648 --use_rdma=true --use_gdr=true --rdma_trace_verbose=true --rdma_device=mlx5_3 --gpu_index=3

# gdr close
./server --port=8003 --max_body_size=2147483648 --socket_max_unwritten_bytes=2147483648 --use_rdma=true --use_gdr=false --rdma_trace_verbose=true --rdma_device=mlx5_3 --gpu_index=3 --rdma_recv_block_type=huge --rdma_memory_pool_max_regions=16
