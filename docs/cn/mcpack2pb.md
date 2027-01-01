# mcpack2pb

`mcpack2pb` 允许使用 protobuf message 解析和序列化 mcpack/compack 数据。它提供运行时解析、序列化接口，以及 `protoc-gen-mcpack` 代码生成插件。

## 生成消息处理代码

构建 brpc 后，`protoc-gen-mcpack` 位于构建输出的 `output/bin` 目录。将该目录加入 `PATH`，在生成 C++ protobuf 代码时同时运行 mcpack2pb 插件：

```bash
protoc --cpp_out=. --mcpack_out=. example.proto
```

插件会把 mcpack/compack 解析和序列化代码插入同名的 `.pb.cc`。生成的 message 会注册对应的 `MessageHandler`。

## 解析和序列化

引入 `mcpack2pb/mcpack2pb.h`，按 protobuf message 的全名查找 handler：

```cpp
mcpack2pb::MessageHandler handler =
    mcpack2pb::find_message_handler("example.SampleMessage");
if (handler.parse_from_iobuf(&request, request_buf)) {
    // request 已填充
}

butil::IOBuf response_buf;
if (!handler.serialize_to_iobuf(
        response, &response_buf, mcpack2pb::FORMAT_MCPACK_V2)) {
    // 处理序列化失败
}
```

如果输入缓冲区还包含后续数据，可以使用 `parse_from_iobuf_prefix`，其返回值为本次解析消费的字节数。compack 数据使用 `FORMAT_COMPACK`。

完整接口见 [mcpack2pb.h](https://github.com/apache/brpc/blob/master/src/mcpack2pb/mcpack2pb.h)，转换行为的测试见 [brpc_mcpack2pb_unittest.cpp](https://github.com/apache/brpc/blob/master/test/brpc_mcpack2pb_unittest.cpp)。
