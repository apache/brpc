set -ex
export LD_LIBRARY_PATH=$LD_LIBRARY_PATH:/usr/local/lib64/:/usr/local/lib

# gdr open
./server --port=8003 --max_body_size=2147483648 --socket_max_unwritten_bytes=2147483648 --use_rdma=true --use_gdr=true --rdma_trace_verbose=true --rdma_device=mlx5_3 --gpu_index=3

# gdr close
./server --port=8003 --max_body_size=2147483648 --socket_max_unwritten_bytes=2147483648 --use_rdma=true --use_gdr=false --rdma_trace_verbose=true --rdma_device=mlx5_3 --gpu_index=3 --rdma_recv_block_type=huge --rdma_memory_pool_max_regions=16
