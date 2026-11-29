set -ex
export LD_LIBRARY_PATH=$LD_LIBRARY_PATH:/usr/local/lib64/:/usr/local/lib

# 1 thread
./client --servers=127.0.0.1:8003 --thread_num=1 --attachment_size=133554432 --max_body_size=2147483648 --socket_max_unwritten_bytes=2147483648 --test_seconds=10 --use_rdma=false --use_gdr=false --rdma_trace_verbose=true  --rdma_device=mlx5_11 --gpu_index=7 
./client --servers=127.0.0.1:8003 --thread_num=1 --attachment_size=133554432 --max_body_size=2147483648 --socket_max_unwritten_bytes=2147483648 --test_seconds=10 --use_rdma=true --use_gdr=false --rdma_trace_verbose=true  --rdma_device=mlx5_11 --gpu_index=7
./client --servers=127.0.0.1:8003 --thread_num=1 --attachment_size=133554432 --max_body_size=2147483648 --socket_max_unwritten_bytes=2147483648 --test_seconds=10 --use_rdma=true --use_gdr=true --rdma_trace_verbose=true  --rdma_device=mlx5_11 --gpu_index=7
./client --servers=127.0.0.1:8003 --thread_num=1 --attachment_size=133554432 --max_body_size=2147483648 --socket_max_unwritten_bytes=2147483648 --test_seconds=10 --use_rdma=true --use_gdr=true --rdma_trace_verbose=true  --rdma_device=mlx5_11 --gpu_index=7 --echo_attachment=true
./client --servers=127.0.0.1:8003 --thread_num=1 --attachment_size=133554432 --max_body_size=2147483648 --socket_max_unwritten_bytes=2147483648 --test_seconds=10 --use_rdma=true --use_gdr=true --rdma_trace_verbose=true  --rdma_device=mlx5_11 --gpu_index=7 --echo_attachment=true --checksum=true

# 8 threads
./client --servers=127.0.0.1:8003 --thread_num=8 --attachment_size=133554432 --max_body_size=2147483648 --socket_max_unwritten_bytes=2147483648 --test_seconds=10 --use_rdma=false --use_gdr=false --rdma_trace_verbose=true  --rdma_device=mlx5_11 --gpu_index=7 
./client --servers=127.0.0.1:8003 --thread_num=8 --attachment_size=133554432 --max_body_size=2147483648 --socket_max_unwritten_bytes=2147483648 --test_seconds=10 --use_rdma=true --use_gdr=false --rdma_trace_verbose=true  --rdma_device=mlx5_11 --gpu_index=7
./client --servers=127.0.0.1:8003 --thread_num=8 --attachment_size=133554432 --max_body_size=2147483648 --socket_max_unwritten_bytes=2147483648 --test_seconds=10 --use_rdma=true --use_gdr=true --rdma_trace_verbose=true  --rdma_device=mlx5_11 --gpu_index=7
./client --servers=127.0.0.1:8003 --thread_num=8 --attachment_size=133554432 --max_body_size=2147483648 --socket_max_unwritten_bytes=2147483648 --test_seconds=10 --use_rdma=true --use_gdr=true --rdma_trace_verbose=true  --rdma_device=mlx5_11 --gpu_index=7 --echo_attachment=true


# 8 threads + consume_on_gpu
./client --servers=127.0.0.1:8003 --thread_num=8 --attachment_size=133554432 --max_body_size=2147483648 --socket_max_unwritten_bytes=2147483648 --test_seconds=10 --use_rdma=true --use_gdr=true --rdma_trace_verbose=true  --rdma_device=mlx5_11 --gpu_index=7 --echo_attachment=true --consume_on_gpu=true
