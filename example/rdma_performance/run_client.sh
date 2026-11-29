set -ex
export LD_LIBRARY_PATH=$LD_LIBRARY_PATH:/usr/local/lib64/:/usr/local/lib

# Benchmark rounds against ONE server started by run_server.sh (start the
# GDR-on server for modes 3/4, the GDR-off server for modes 1/2). Rounds:
#   1) TCP 1 thread          2) RDMA 1 thread         3) GDR 1 thread
#   4) GDR+echo 1 thread     5) GDR+echo+checksum 1 thread
#   6) TCP 8 threads         7) RDMA 8 threads        8) GDR 8 threads
#   9) GDR+echo+consume_on_gpu 8 threads
# Adapt the machine-specific parameters to your environment:
#   --rdma_device / --gpu_index: local NIC name / GPU index
#   --attachment_size: bytes per request; --max_body_size /
#     --socket_max_unwritten_bytes must cover it on BOTH ends
# Notes:
#   - Rounds 5 (checksum) is expected to be much slower: the device attachment
#     is D2H-copied on both ends to compute/verify the checksum.
#   - Round 9 (--consume_on_gpu) fills the device attachment with a fresh
#     pattern per request and verifies the echoed bytes; it reports
#     "VerifiedAttachments" and any mismatch on failure.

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
