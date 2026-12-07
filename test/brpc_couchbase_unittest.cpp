// Licensed to the Apache Software Foundation (ASF) under one
// or more contributor license agreements.  See the NOTICE file
// distributed with this work for additional information
// regarding copyright ownership.  The ASF licenses this file
// to you under the Apache License, Version 2.0 (the
// "License"); you may not use this file except in compliance
// with the License.  You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing,
// software distributed under the License is distributed on an
// "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
// KIND, either express or implied.  See the License for the
// specific language governing permissions and limitations
// under the License.

#include <brpc/couchbase.h>
#include <brpc/policy/couchbase_protocol.h>
#include <brpc/socket.h>
#include <butil/sys_byteorder.h>
#include <butil/iobuf.h>
#include <butil/logging.h>
#include <gflags/gflags.h>
#include <gtest/gtest.h>

namespace brpc {
DECLARE_int32(idle_timeout_second);
DECLARE_uint64(max_body_size);
}

int main(int argc, char* argv[]) {
  brpc::FLAGS_idle_timeout_second = 0;
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

namespace {

// Unit Tests - No Server Required
class CouchbaseUnitTest : public testing::Test {};

TEST_F(CouchbaseUnitTest, ManifestJsonNesting) {
  brpc::CouchbaseManifestManager manager;
  brpc::CouchbaseManifestManager::CollectionManifest manifest;
  const std::string prefix = "{\"uid\":\"1\",\"scopes\":[],\"extra\":";
  auto make_json = [&](size_t depth) {
    return prefix + std::string(depth, '[') + "0"
        + std::string(depth, ']') + "}";
  };
  // The root object plus 99 arrays reaches the accepted depth of 100.
  // Keep explicit expectations to independently check this boundary.
  EXPECT_TRUE(manager.jsonToCollectionManifest(make_json(99), &manifest));
  EXPECT_FALSE(manager.jsonToCollectionManifest(make_json(100), &manifest));
  EXPECT_FALSE(manager.jsonToCollectionManifest(make_json(20000), &manifest));
  EXPECT_TRUE(manager.jsonToCollectionManifest(
      "{\"uid\":\"1\",\"scopes\":[],\"extra\":\"[\\\"{]\"}", &manifest));
  std::string with_nul = "{\"uid\":\"1\",\"scopes\":[]}";
  with_nul.push_back('\0');
  with_nul += "[]";
  EXPECT_FALSE(manager.jsonToCollectionManifest(with_nul, &manifest));
}

TEST_F(CouchbaseUnitTest, RejectOversizedResponseBeforeBufferingBody) {
  GFLAGS_NAMESPACE::FlagSaver flag_saver;
  brpc::FLAGS_max_body_size = 1024;

  brpc::SocketId id;
  brpc::SocketOptions options;
  ASSERT_EQ(0, brpc::Socket::Create(options, &id));
  brpc::SocketUniquePtr socket;
  ASSERT_EQ(0, brpc::Socket::Address(id, &socket));
  ASSERT_EQ(0, socket->ReleaseAdditionalReference());

  brpc::policy::CouchbaseResponseHeader couchbase_header = {};
  couchbase_header.magic = brpc::policy::CB_MAGIC_RESPONSE;
  couchbase_header.total_body_length = butil::HostToNet32(1025);
  butil::IOBuf couchbase_buf;
  couchbase_buf.append(&couchbase_header, sizeof(couchbase_header));
  EXPECT_EQ(brpc::PARSE_ERROR_TOO_BIG_DATA,
            brpc::policy::ParseCouchbaseMessage(
                &couchbase_buf, socket.get(), false, nullptr).error());

  socket.reset();
  EXPECT_EQ(-1, brpc::Socket::Status(id));
}

TEST_F(CouchbaseUnitTest, RequestBuilders) {
  brpc::CouchbaseOperations::CouchbaseRequest req;
  req.Clear();
  req.helloRequest();
  req.authenticateRequest("user", "pass");
  req.selectBucketRequest("bucket");
  req.addRequest("key", "value", 0, 0, 0);
  req.getRequest("key");
  req.upsertRequest("key", "value", 0, 0, 0);
  req.deleteRequest("key");
  EXPECT_TRUE(true);
}

TEST_F(CouchbaseUnitTest, ResultStruct) {
  brpc::CouchbaseOperations::Result result;
  
  result.success = true;
  result.error_message = "Test";
  result.value = R"({"test": "data"})";
  result.status_code = 0x01;
  
  EXPECT_TRUE(result.success);
  EXPECT_EQ("Test", result.error_message);
  EXPECT_EQ(R"({"test": "data"})", result.value);
  EXPECT_EQ(0x01, result.status_code);
  
  result.success = false;
  result.error_message = "";
  result.value = "";
  result.status_code = 0x00;
  
  EXPECT_FALSE(result.success);
  EXPECT_TRUE(result.error_message.empty());
  EXPECT_TRUE(result.value.empty());
  EXPECT_EQ(0x00, result.status_code);
}

// The header fields are attacker-controlled, extras_length + key_length may
// exceed total_body_length. popManifest/popCollectionId must not treat the
// underflowed remainder as a value size and drain the pipelined buffer.
TEST_F(CouchbaseUnitTest, CollectionResponseWithInconsistentBodyLength) {
  const std::string next_response(64, 'A');

  brpc::policy::CouchbaseResponseHeader header = {};
  header.magic = brpc::policy::CB_MAGIC_RESPONSE;
  header.command = brpc::policy::CB_GET_COLLECTIONS_MANIFEST;
  header.extras_length = 1;
  header.total_body_length = 0;

  brpc::CouchbaseOperations::CouchbaseResponse res;
  res.rawBuffer().append(&header, sizeof(header));
  res.rawBuffer().append(next_response);
  std::string manifest = "untouched";
  EXPECT_FALSE(res.popManifest(&manifest));
  EXPECT_EQ("untouched", manifest);
  EXPECT_EQ(sizeof(header) + next_response.size(), res.rawBuffer().size());

  header.command = brpc::policy::CB_COLLECTIONS_GET_CID;
  header.status = 1;
  brpc::CouchbaseOperations::CouchbaseResponse res2;
  res2.rawBuffer().append(&header, sizeof(header));
  res2.rawBuffer().append(next_response);
  uint8_t collection_id = 0;
  EXPECT_FALSE(res2.popCollectionId(&collection_id));
  EXPECT_EQ(sizeof(header) + next_response.size(), res2.rawBuffer().size());
}

// total_body_length already counts the 12-byte extras (8-byte manifest id +
// 4-byte collection id). popCollectionId must consume exactly one message on
// success; popping total_body_length again after the extras would eat 12 bytes
// of the next pipelined response and misalign the remaining responses in this
// batch.
TEST_F(CouchbaseUnitTest, CollectionIdSuccessConsumesExactBody) {
  const std::string next_response(64, 'A');

  brpc::policy::CouchbaseResponseHeader header = {};
  header.magic = brpc::policy::CB_MAGIC_RESPONSE;
  header.command = brpc::policy::CB_COLLECTIONS_GET_CID;
  header.status = 0;
  header.extras_length = 12;
  header.total_body_length = 12;  // 8-byte manifest id + 4-byte collection id

  char extras[12] = {0};
  extras[11] = 42;  // collection id in the low byte of the 4-byte field

  brpc::CouchbaseOperations::CouchbaseResponse res;
  res.rawBuffer().append(&header, sizeof(header));
  res.rawBuffer().append(extras, sizeof(extras));
  res.rawBuffer().append(next_response);

  uint8_t collection_id = 0;
  EXPECT_TRUE(res.popCollectionId(&collection_id));
  EXPECT_EQ(42, collection_id);
  // Exactly one message consumed; the following response is left intact.
  EXPECT_EQ(next_response.size(), res.rawBuffer().size());
}

// A success response may claim extras_length >= 12 while total_body_length is
// shorter than the 12 bytes the manifest id + collection id reads need. The
// guard must reject it and drop exactly the malformed message, leaving the next
// pipelined response aligned.
TEST_F(CouchbaseUnitTest, CollectionIdSuccessBodyShorterThanExtras) {
  const std::string next_response(64, 'A');
  const std::string body(4, 'B');

  brpc::policy::CouchbaseResponseHeader header = {};
  header.magic = brpc::policy::CB_MAGIC_RESPONSE;
  header.command = brpc::policy::CB_COLLECTIONS_GET_CID;
  header.status = 0;
  header.extras_length = 12;
  // Shorter than the 12-byte extras the success path reads.
  header.total_body_length = static_cast<uint32_t>(body.size());

  brpc::CouchbaseOperations::CouchbaseResponse res;
  res.rawBuffer().append(&header, sizeof(header));
  res.rawBuffer().append(body);
  res.rawBuffer().append(next_response);

  uint8_t collection_id = 7;
  EXPECT_FALSE(res.popCollectionId(&collection_id));
  EXPECT_EQ(7, collection_id);
  // Only the malformed message is dropped; the next response is untouched.
  EXPECT_EQ(next_response.size(), res.rawBuffer().size());
}

// popCounter carries the same obligation. It is private and currently has no
// caller because popIncrement/popDecrement are commented out in couchbase.h, so
// these two cases pin the behaviour down before they are re-enabled. The test
// build already compiles with -fno-access-control, so the method is reachable.
TEST_F(CouchbaseUnitTest, CounterResponseWithInconsistentBodyLength) {
  const std::string next_response(64, 'A');

  brpc::policy::CouchbaseResponseHeader header = {};
  header.magic = brpc::policy::CB_MAGIC_RESPONSE;
  header.command = brpc::policy::CB_BINARY_INCREMENT;
  header.status = 0;
  header.extras_length = 8;       // claims extras...
  header.total_body_length = 0;   // ...but declares an empty body

  brpc::CouchbaseOperations::CouchbaseResponse res;
  res.rawBuffer().append(&header, sizeof(header));
  res.rawBuffer().append(next_response);

  uint64_t new_value = 7;
  uint64_t cas_value = 7;
  EXPECT_FALSE(res.popCounter(brpc::policy::CB_BINARY_INCREMENT, &new_value,
                              &cas_value));
  EXPECT_EQ(7u, new_value);
  EXPECT_EQ(7u, cas_value);
  // Only the malformed message is dropped; the next response is untouched.
  EXPECT_EQ(next_response.size(), res.rawBuffer().size());
}

// A success response whose body is not the mandatory 8-byte counter value is
// rejected, but those bytes still belong to this message.
TEST_F(CouchbaseUnitTest, CounterBodyThatIsNotACounterIsDropped) {
  const std::string next_response(64, 'A');
  const std::string body(4, 'B');

  brpc::policy::CouchbaseResponseHeader header = {};
  header.magic = brpc::policy::CB_MAGIC_RESPONSE;
  header.command = brpc::policy::CB_BINARY_INCREMENT;
  header.status = 0;
  header.extras_length = 0;
  header.total_body_length = static_cast<uint32_t>(body.size());

  brpc::CouchbaseOperations::CouchbaseResponse res;
  res.rawBuffer().append(&header, sizeof(header));
  res.rawBuffer().append(body);
  res.rawBuffer().append(next_response);

  uint64_t new_value = 7;
  uint64_t cas_value = 7;
  EXPECT_FALSE(res.popCounter(brpc::policy::CB_BINARY_INCREMENT, &new_value,
                              &cas_value));
  EXPECT_EQ(7u, new_value);
  EXPECT_EQ(7u, cas_value);
  EXPECT_EQ(next_response.size(), res.rawBuffer().size());
}

// popVersion has the same obligation as popCollectionId: consume exactly the
// message its header declares. A response whose extras_length exceeds
// total_body_length used to make it pop past the end of its own message, so the
// next popped response in the batch started mid-message.
TEST_F(CouchbaseUnitTest, VersionResponseWithInconsistentBodyLength) {
  const std::string next_response(64, 'A');

  brpc::policy::CouchbaseResponseHeader header = {};
  header.magic = brpc::policy::CB_MAGIC_RESPONSE;
  header.command = brpc::policy::CB_BINARY_VERSION;
  header.status = 0;
  header.extras_length = 4;       // claims extras...
  header.total_body_length = 0;   // ...but declares an empty body

  brpc::CouchbaseOperations::CouchbaseResponse res;
  res.rawBuffer().append(&header, sizeof(header));
  res.rawBuffer().append(next_response);

  std::string version = "untouched";
  EXPECT_FALSE(res.popVersion(&version));
  EXPECT_EQ("untouched", version);
  EXPECT_EQ(next_response.size(), res.rawBuffer().size());
}

// A caller that passes no output string still owns the value bytes.
TEST_F(CouchbaseUnitTest, VersionSuccessWithoutOutputConsumesValue) {
  const std::string next_response(64, 'A');
  const std::string body("7.2.0");

  brpc::policy::CouchbaseResponseHeader header = {};
  header.magic = brpc::policy::CB_MAGIC_RESPONSE;
  header.command = brpc::policy::CB_BINARY_VERSION;
  header.status = 0;
  header.extras_length = 0;
  header.total_body_length = static_cast<uint32_t>(body.size());

  brpc::CouchbaseOperations::CouchbaseResponse res;
  res.rawBuffer().append(&header, sizeof(header));
  res.rawBuffer().append(body);
  res.rawBuffer().append(next_response);

  EXPECT_TRUE(res.popVersion(NULL));
  EXPECT_EQ(next_response.size(), res.rawBuffer().size());
}

TEST_F(CouchbaseUnitTest, EdgeCases) {
  brpc::CouchbaseOperations::CouchbaseRequest req;
  req.addRequest("", "value", 0, 0, 0);
  req.addRequest("key", "", 0, 0, 0);
  req.addRequest(std::string(1000, 'x'), "val", 0, 0, 0);
  req.addRequest("key", std::string(10000, 'x'), 0, 0, 0);
  req.addRequest("test::special::!!!","val", 0, 0, 0);
  req.addRequest("key", R"({"unicode":"123"})", 0, 0, 0);
  EXPECT_TRUE(true);
}

}  // namespace
