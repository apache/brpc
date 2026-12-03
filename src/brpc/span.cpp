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


#include <netinet/in.h>
#include <functional>
#include <gflags/gflags.h>
#include <leveldb/db.h>
#include <leveldb/comparator.h>
#include "bthread/bthread.h"
#include "butil/scoped_lock.h"
#include "butil/thread_local.h"
#include "butil/string_printf.h"
#include "butil/time.h"
#include "butil/logging.h"
#include "butil/object_pool.h"
#include "butil/fast_rand.h"
#include "butil/file_util.h"
#include "butil/files/file_enumerator.h"
#include "brpc/shared_object.h"
#include "brpc/reloadable_flags.h"
#include "brpc/span.h"

#define BRPC_SPAN_INFO_SEP "\1"

namespace brpc {

// Callback for creating a new bthread span when creating a new bthread.
// This is called by bthread layer when BTHREAD_INHERIT_SPAN flag is set.
// Returns a heap-allocated weak_ptr<Span>* as void*, or nullptr if span creation fails.
void* CreateBthreadSpanAsVoid() {
    const int64_t received_us = butil::cpuwide_time_us();
    const int64_t base_realtime = butil::gettimeofday_us() - received_us;
    std::shared_ptr<Span> span = Span::CreateBthreadSpan("Bthread", base_realtime);

    if (!span) {
        return nullptr;
    }
    return new std::weak_ptr<Span>(span);
}

void DestroyRpczParentSpan(void* ptr) {
    if (ptr) {
        delete static_cast<std::weak_ptr<Span>*>(ptr);
    }
}

static void DestroyPthreadParentSpan(void* ptr) {
    // Callbacks registered before this one may still look up the parent.
    bthread::tls_bls().rpcz_parent_span = nullptr;
    DestroyRpczParentSpan(ptr);
}

void EndBthreadSpan() {
    std::shared_ptr<Span> span = GetTlsParentSpan();
    if (span) {
        span->set_ending_tid(bthread_self());
    }

    ClearTlsParentSpan();
}

void SetTlsParentSpan(std::shared_ptr<Span> span) {
    auto parent = static_cast<std::weak_ptr<Span>*>(bthread::tls_bls().rpcz_parent_span);
    if (parent != nullptr) {
        *parent = span;
        return;
    }

    parent = new std::weak_ptr<Span>(span);
    // TaskGroup::task_runner cleans up bthreads, including those on pthread stacks.
    if (bthread_self() == INVALID_BTHREAD &&
        butil::thread_atexit(DestroyPthreadParentSpan, parent) != 0) {
        delete parent;
        return;
    }
    bthread::tls_bls().rpcz_parent_span = parent;
}

std::shared_ptr<Span> GetTlsParentSpan() {
    using namespace bthread;
    LocalStorage ls = tls_bls();
    if (!ls.rpcz_parent_span) {
        return nullptr;
    }

    auto weak_ptr = static_cast<std::weak_ptr<Span>*>(ls.rpcz_parent_span);
    return weak_ptr->lock();
}

void ClearTlsParentSpan() {
    using namespace bthread;
    LocalStorage ls = tls_bls();
    if (ls.rpcz_parent_span) {
        static_cast<std::weak_ptr<Span>*>(ls.rpcz_parent_span)->reset();
    }
}

bool HasTlsParentSpan() {
    using namespace bthread;
    LocalStorage ls = tls_bls();
    if (!ls.rpcz_parent_span) {
        return false;
    }

    auto weak_ptr = static_cast<std::weak_ptr<Span>*>(ls.rpcz_parent_span);
    return !weak_ptr->expired();
}


void SpanDeleter::operator()(Span* r) const {
    if (r == nullptr) {
        return;
    }

    // All children will be destroyed automatically along with the list.
    // The list holds std::shared_ptr<> which will trigger deletion of
    // children.
    r->_client_list.clear();
    r->_info.clear();
    butil::return_object(r);
}

const int64_t SPAN_DELETE_INTERVAL_US = 10000000L/*10s*/;

DEFINE_string(rpcz_database_dir, "./rpc_data/rpcz",
              "For storing requests/contexts collected by rpcz.");

// TODO: collected per second is customizable.
// const int32_t MAX_RPCZ_MAX_SPAN_PER_SECOND = 10000;
// DEFINE_int32(rpcz_max_span_per_second, MAX_RPCZ_MAX_SPAN_PER_SECOND,
//              "Index so many spans per second at most");
// static bool validate_rpcz_max_span_per_second(const char*, int32_t val) {
//     return (val >= 1 && val <= MAX_RPCZ_MAX_SPAN_PER_SECOND);
// }
// BRPC_VALIDATE_GFLAG(rpcz_max_span_per_second,
//                          validate_rpcz_max_span_per_second);

DEFINE_int32(rpcz_keep_span_seconds, 3600,
             "Keep spans for at most so many seconds");
BRPC_VALIDATE_GFLAG(rpcz_keep_span_seconds, PositiveInteger);

DEFINE_bool(rpcz_keep_span_db, false, "Don't remove DB of rpcz at program's exit");

DEFINE_int64(rpcz_save_span_min_latency_us, 0, "The minimum latency microseconds of span saved");
BRPC_VALIDATE_GFLAG(rpcz_save_span_min_latency_us, NonNegativeInteger);

struct IdGen {
    bool init;
    uint16_t seq;
    uint64_t current_random;
    butil::FastRandSeed seed;
};

static BUTIL_THREAD_LOCAL(IdGen, tls_trace_id_gen, { false, 0, 0, { { 0, 0 } } });
static BUTIL_THREAD_LOCAL(IdGen, tls_span_id_gen, { false, 0, 0, { { 0, 0 } } });

inline uint64_t UpdateTLSRandom64(IdGen* g) {
    if (!g->init) {
        g->init = true;
        init_fast_rand_seed(&g->seed);
    }
    const uint64_t val = fast_rand(&g->seed);
    g->current_random = val;
    return val;
}

inline uint64_t GenerateSpanId() {
    // 0 is an invalid Id
    IdGen* g = &tls_span_id_gen();
    if (g->seq == 0) {
        UpdateTLSRandom64(g);
        g->seq = 1;
    }
    return (g->current_random & 0xFFFFFFFFFFFF0000ULL) | g->seq++;
}

inline uint64_t GenerateTraceId() {
    // 0 is an invalid Id
    IdGen* g = &tls_trace_id_gen();
    if (g->seq == 0) {
        UpdateTLSRandom64(g);
        g->seq = 1;
    }
    return (g->current_random & 0xFFFFFFFFFFFF0000ULL) | g->seq++;
}

Span::Span(Forbidden) {
    CHECK_EQ(0, pthread_spin_init(&_info_spinlock, 0))
        << "Failed to initialize _info_spinlock";
    CHECK_EQ(0, pthread_spin_init(&_client_list_spinlock, 0))
        << "Failed to initialize _client_list_spinlock";
}

Span::~Span() {
    pthread_spin_destroy(&_client_list_spinlock);
    pthread_spin_destroy(&_info_spinlock);
}

std::shared_ptr<Span> Span::CreateClientSpan(const std::string& full_method_name,
                                             int64_t base_real_us) {
    Span* span_raw = butil::get_object<Span>(Forbidden());
    if (__builtin_expect(span_raw == nullptr, 0)) {
        return nullptr;
    }
    std::shared_ptr<Span> span(span_raw, SpanDeleter());
    span->_submitted.store(false, butil::memory_order_relaxed);
    span->_log_id = 0;
    span->_base_cid = INVALID_BTHREAD_ID;
    span->_ending_cid = INVALID_BTHREAD_ID;  // Client Span uses ending_cid
    span->_type = SPAN_TYPE_CLIENT;
    span->_async = false;
    span->_protocol = PROTOCOL_UNKNOWN;
    span->_error_code = 0;
    span->_request_size = 0;
    span->_response_size = 0;
    span->_base_real_us = base_real_us;
    span->_received_real_us = 0;
    span->_start_parse_real_us = 0;
    span->_start_callback_real_us = 0;
    span->_start_send_real_us = 0;
    span->_sent_real_us = 0;
    span->_full_method_name = full_method_name;
    span->_info.clear();
    std::shared_ptr<Span> parent = Span::tls_parent();
    if (parent) {
        span->_trace_id = parent->trace_id();
        span->_parent_span_id = parent->span_id();
        span->_local_parent = parent;
        {
            BAIDU_SCOPED_LOCK(parent->_client_list_spinlock);
            parent->_client_list.push_back(span);
        }
    } else {
        span->_trace_id = GenerateTraceId();
        span->_parent_span_id = 0;
    }
    span->_span_id = GenerateSpanId();
    return span;
}

std::shared_ptr<Span> Span::CreateBthreadSpan(const std::string& full_method_name,
                                              int64_t base_real_us) {
    std::shared_ptr<Span> parent = Span::tls_parent();
    Span* span_raw = butil::get_object<Span>(Forbidden());
    if (__builtin_expect(span_raw == nullptr, 0)) {
        return nullptr;
    }
    std::shared_ptr<Span> span(span_raw, SpanDeleter());
    span->_submitted.store(false, butil::memory_order_relaxed);
    span->_log_id = 0;
    span->_base_cid = INVALID_BTHREAD_ID;
    span->_ending_tid = INVALID_BTHREAD;  // Bthread Span uses ending_tid
    span->_type = SPAN_TYPE_BTHREAD;
    span->_async = false;
    span->_protocol = PROTOCOL_UNKNOWN;
    span->_error_code = 0;
    span->_request_size = 0;
    span->_response_size = 0;
    span->_base_real_us = base_real_us;
    span->_received_real_us = 0;
    span->_start_parse_real_us = 0;
    span->_start_callback_real_us = 0;
    span->_start_send_real_us = 0;
    span->_sent_real_us = 0;
    span->_full_method_name = full_method_name;
    span->_info.clear();

    if (parent) {
        span->_trace_id = parent->trace_id();
        span->_parent_span_id = parent->span_id();
        span->_local_parent = parent;
        {
            BAIDU_SCOPED_LOCK(parent->_client_list_spinlock);
            parent->_client_list.push_back(span);
        }
    } else {
        span->_trace_id = GenerateTraceId();
        span->_parent_span_id = 0;
    }

    span->_span_id = GenerateSpanId();
    return span;
}

inline const std::string& unknown_span_name() {
    // thread-safe in gcc.
    static std::string s_unknown_method_name = "unknown_method";
    return s_unknown_method_name;
}

std::shared_ptr<Span> Span::CreateServerSpan(
    const std::string& full_method_name,
    uint64_t trace_id, uint64_t span_id, uint64_t parent_span_id,
    int64_t base_real_us) {
    Span* span_raw = butil::get_object<Span>(Forbidden());
    if (__builtin_expect(span_raw == nullptr, 0)) {
        return nullptr;
    }
    std::shared_ptr<Span> span(span_raw, SpanDeleter());
    span->_submitted.store(false, butil::memory_order_relaxed);
    span->_trace_id = (trace_id ? trace_id : GenerateTraceId());
    span->_span_id = (span_id ? span_id : GenerateSpanId());
    span->_parent_span_id = parent_span_id;
    span->_log_id = 0;
    span->_base_cid = INVALID_BTHREAD_ID;
    span->_ending_cid = INVALID_BTHREAD_ID;  // Server Span uses ending_cid
    span->_type = SPAN_TYPE_SERVER;
    span->_async = false;
    span->_protocol = PROTOCOL_UNKNOWN;
    span->_error_code = 0;
    span->_request_size = 0;
    span->_response_size = 0;
    span->_base_real_us = base_real_us;
    span->_received_real_us = 0;
    span->_start_parse_real_us = 0;
    span->_start_callback_real_us = 0;
    span->_start_send_real_us = 0;
    span->_sent_real_us = 0;
    span->_full_method_name = (!full_method_name.empty() ?
                               full_method_name : unknown_span_name());
    span->_info.clear();
    return span;
}

std::shared_ptr<Span> Span::CreateServerSpan(
    uint64_t trace_id, uint64_t span_id, uint64_t parent_span_id,
    int64_t base_real_us) {
    return CreateServerSpan(unknown_span_name(), trace_id, span_id,
                            parent_span_id, base_real_us);
}

void Span::ResetServerSpanName(const std::string& full_method_name) {
    _full_method_name = (!full_method_name.empty() ?
                         full_method_name : unknown_span_name());
}

void Span::submit(int64_t cpuwide_us) {
    // Called for server spans and root client spans (those without a local
    // parent). Child client spans are serialized under their parent via
    // _client_list instead.
    EndAsParent();
    // If memory allocation fails, the server span will not be submitted for persistence.
    // The server span will be destroyed later when its shared_ptr refcount drops to zero
    // Child spans (held in _client_list) will also be destroyed when
    // their refcounts reach zero.
    (new SpanContainer(shared_from_this()))->submit(cpuwide_us);
}

void Span::Annotate(const char* fmt, ...) {
    const int64_t anno_time = butil::cpuwide_time_us() + _base_real_us;
    BAIDU_SCOPED_LOCK(_info_spinlock);
    butil::string_appendf(&_info, BRPC_SPAN_INFO_SEP "%lld ",
                         (long long)anno_time);
    va_list ap;
    va_start(ap, fmt);
    butil::string_vappendf(&_info, fmt, ap);
    va_end(ap);
}

void Span::Annotate(const char* fmt, va_list args) {
    const int64_t anno_time = butil::cpuwide_time_us() + _base_real_us;
    BAIDU_SCOPED_LOCK(_info_spinlock);
    butil::string_appendf(&_info, BRPC_SPAN_INFO_SEP "%lld ",
                         (long long)anno_time);
    butil::string_vappendf(&_info, fmt, args);
}

void Span::Annotate(const std::string& info) {
    const int64_t anno_time = butil::cpuwide_time_us() + _base_real_us;
    BAIDU_SCOPED_LOCK(_info_spinlock);
    butil::string_appendf(&_info, BRPC_SPAN_INFO_SEP "%lld ",
                         (long long)anno_time);
    _info.append(info);
}

void Span::AnnotateCStr(const char* info, size_t length) {
    const int64_t anno_time = butil::cpuwide_time_us() + _base_real_us;
    BAIDU_SCOPED_LOCK(_info_spinlock);
    butil::string_appendf(&_info, BRPC_SPAN_INFO_SEP "%lld ",
                         (long long)anno_time);
    if (length <= 0) {
        _info.append(info);
    } else {
        _info.append(info, length);
    }
}

size_t Span::CountClientSpans() const {
    size_t n = 1;
    {
        BAIDU_SCOPED_LOCK(_client_list_spinlock);
        for (const auto& child : _client_list) {
            n += child->CountClientSpans();
        }
    }
    return n;
}

int64_t Span::GetStartRealTimeUs() const {
    return _type == SPAN_TYPE_SERVER ? _received_real_us : _start_send_real_us;
}

int64_t Span::GetEndRealTimeUs() const {
    int64_t result = 0;
    result = std::max(result, _received_real_us);
    result = std::max(result, _start_parse_real_us);
    result = std::max(result, _start_callback_real_us);
    result = std::max(result, _start_send_real_us);
    result = std::max(result, _sent_real_us);
    return result;
}

SpanInfoExtractor::SpanInfoExtractor(const char* info)
    : _sp(info, *BRPC_SPAN_INFO_SEP) {
}

bool SpanInfoExtractor::PopAnnotation(
    int64_t before_this_time, int64_t* time, std::string* annotation) {
    for (; _sp != nullptr; ++_sp) {
        butil::StringSplitter sp_time(_sp.field(), _sp.field() + _sp.length(), ' ');
        if (sp_time) {
            char* endptr;
            const int64_t anno_time = strtoll(sp_time.field(), &endptr, 10);
            if (*endptr == ' ') {
                if (before_this_time <= anno_time) {
                    return false;
                }
                *time = anno_time;
                ++sp_time;
                annotation->assign(
                    sp_time.field(),
                    _sp.field() + _sp.length() - sp_time.field());
                ++_sp;
                return true;
            }
        }
        LOG(ERROR) << "Unknown annotation: "
                    << std::string(_sp.field(), _sp.length());
    }
    return false;
}

bool CanAnnotateSpan() {
    return HasTlsParentSpan();
}

void AnnotateSpan(const char* fmt, ...) {
    std::shared_ptr<Span> span = GetTlsParentSpan();
    if (span) { // TRACEPRINTF checks CanAnnotateSpan, but this is safer.
        va_list ap;
        va_start(ap, fmt);
        span->Annotate(fmt, ap);
        va_end(ap);
    }
}

void AnnotateSpanEx(std::shared_ptr<Span> span, const char* fmt, ...) {
    if (span) {
        va_list ap;
        va_start(ap, fmt);
        span->Annotate(fmt, ap);
        va_end(ap);
    }
}

class SpanDB : public SharedObject {
public:
    leveldb::DB* id_db;
    leveldb::DB* time_db;
    std::string id_db_name;
    std::string time_db_name;

    SpanDB() : id_db(nullptr), time_db(nullptr) { }
    static SpanDB* Open();
    leveldb::Status Index(std::shared_ptr<const Span> span, std::string* value_buf);
    leveldb::Status RemoveSpansBefore(int64_t tm);

private:
    static void Swap(SpanDB& db1, SpanDB& db2) {
        std::swap(db1.id_db, db2.id_db);
        std::swap(db1.id_db_name, db2.id_db_name);
        std::swap(db1.time_db, db2.time_db);
        std::swap(db1.time_db_name, db2.time_db_name);
    }

    ~SpanDB() {
        if (id_db == nullptr && time_db == nullptr) {
            return;
        }
        delete id_db;
        delete time_db;
        if (!FLAGS_rpcz_keep_span_db) {
            butil::DeleteFile(butil::FilePath(id_db_name), true);
            butil::DeleteFile(butil::FilePath(time_db_name), true);
        }
    }
};

static bool started_span_indexing = false;
static pthread_once_t start_span_indexing_once = PTHREAD_ONCE_INIT;
static int64_t g_last_time_key = 0;
static int64_t g_last_delete_tm = 0;

// Following variables are monitored by builtin services, thus non-static.
static pthread_mutex_t g_span_db_mutex = PTHREAD_MUTEX_INITIALIZER;
// The collector already dumps samples on a single thread. This mutex also
// serializes persistence with shutdown and is intentionally never destroyed,
// so collector callbacks can still acquire it after the exit guard has run.
static pthread_mutex_t g_span_dump_mutex = PTHREAD_MUTEX_INITIALIZER;
static bool g_span_ending = false;  // don't open span again if this var is true.
// Can't use intrusive_ptr which has ctor/dtor issues.
static SpanDB* g_span_db = nullptr;
bool has_span_db() {
    BAIDU_SCOPED_LOCK(g_span_db_mutex);
    return g_span_db != nullptr;
}
bvar::CollectorSpeedLimit g_span_sl = BVAR_COLLECTOR_SPEED_LIMIT_INITIALIZER;
static bvar::DisplaySamplingRatio s_display_sampling_ratio(
    "rpcz_sampling_ratio", &g_span_sl);

struct SpanEarlier {
    bool operator()(const bvar::Collected* c1, const bvar::Collected* c2) const {
        const SpanContainer* container1 = static_cast<const SpanContainer*>(c1);
        const SpanContainer* container2 = static_cast<const SpanContainer*>(c2);
        
        const int64_t time1 = container1->span()->GetStartRealTimeUs();
        const int64_t time2 = container2->span()->GetStartRealTimeUs();
        
        return time1 < time2;
    }
};
class SpanPreprocessor : public bvar::CollectorPreprocessor {
public:
    void process(std::vector<bvar::Collected*> & list) {
        // Sort spans by their starting time so that the code on making
        // time monotonic in Span::Index works better.
        std::sort(list.begin(), list.end(), SpanEarlier());
    }
};
static SpanPreprocessor* g_span_prep = nullptr;

bvar::CollectorSpeedLimit* Span::speed_limit() {
    return &g_span_sl;
}

bvar::CollectorPreprocessor* Span::preprocessor() {
    return g_span_prep;
}

static bool ResetSpanDB(SpanDB* db) {
    SpanDB* old_db = nullptr;
    {
        BAIDU_SCOPED_LOCK(g_span_db_mutex);
        // Opening a DB can overlap with StopSpanIndexing(). Never publish it
        // after shutdown has started.
        if (db != nullptr && g_span_ending) {
            return false;
        }
        old_db = g_span_db;
        g_span_db = db;
        if (g_span_db) {
            g_span_db->AddRefManually();
        }
    }
    if (old_db) {
        old_db->RemoveRefManually();
    }
    return true;
}

void StopSpanIndexing() {
    // Reject new dumps before waiting for the current one. Do not hold the DB
    // mutex while acquiring the dump mutex: the dumper also needs the DB mutex.
    {
        BAIDU_SCOPED_LOCK(g_span_db_mutex);
        g_span_ending = true;
    }
    BAIDU_SCOPED_LOCK(g_span_dump_mutex);
    ResetSpanDB(nullptr);
}

// Defined after the flags in this translation unit so this destructor runs
// before their destructors. Registering cleanup lazily in StartSpanIndexing is
// too late when the first dump starts during process exit.
struct SpanIndexingExitGuard {
    ~SpanIndexingExitGuard() { StopSpanIndexing(); }
};
// No explicit reference is needed: the compiler registers its destructor for
// normal process exit (e.g. via __cxa_atexit). When this translation unit is
// linked in, optimization must preserve the StopSpanIndexing() side effects.
static SpanIndexingExitGuard g_span_indexing_exit_guard;

static void StartSpanIndexing() {
    g_span_prep = new SpanPreprocessor;
    started_span_indexing = true;
}

static int StartIndexingIfNeeded() {
    if (pthread_once(&start_span_indexing_once, StartSpanIndexing) != 0) {
        return -1;
    }
    return started_span_indexing ? 0 : -1;
}

inline int GetSpanDB(butil::intrusive_ptr<SpanDB>* db) {
    BAIDU_SCOPED_LOCK(g_span_db_mutex);
    if (g_span_db != nullptr) {
        *db = g_span_db;
        return 0;
    }
    return -1;
}

void Span::Submit(std::shared_ptr<Span> span, int64_t cpuwide_time_us) {
    // Submit root spans without a local parent. Server spans and root client
    // spans are submitted independently; child client spans with a live local
    // parent are serialized under the parent to avoid duplicate submissions.
    if (span->local_parent().expired() && span->try_mark_submitted()) {
        span->submit(cpuwide_time_us);
    }
}

static void Span2Proto(const Span* span, RpczSpan* out) {
    out->set_trace_id(span->trace_id());
    out->set_span_id(span->span_id());
    out->set_parent_span_id(span->parent_span_id());
    out->set_log_id(span->log_id());
    out->set_base_cid(span->base_cid().value);
    out->set_ending_cid(span->ending_cid().value);
    out->set_remote_ip(butil::ip2int(span->remote_side().ip));
    out->set_remote_port(span->remote_side().port);
    out->set_type(span->type());
    out->set_async(span->async());
    out->set_protocol(span->protocol());
    out->set_request_size(span->request_size());
    out->set_response_size(span->response_size());
    out->set_received_real_us(span->received_real_us());
    out->set_start_parse_real_us(span->start_parse_real_us());
    out->set_start_callback_real_us(span->start_callback_real_us());
    out->set_start_send_real_us(span->start_send_real_us());
    out->set_sent_real_us(span->sent_real_us());
    out->set_full_method_name(span->full_method_name());
    // info() returns by value for thread safety (see span.h for details).
    out->set_info(span->info());
    out->set_error_code(span->error_code());
}

inline void ToBigEndian(uint64_t n, uint32_t* buf) {
    buf[0] = htonl(n >> 32);
    buf[1] = htonl(n & 0xFFFFFFFFUL);
}

inline uint64_t ToLittleEndian(const uint32_t* buf) {
    return (((uint64_t)ntohl(buf[0])) << 32) | ntohl(buf[1]);
}

SpanDB* SpanDB::Open() {
    // Remove old rpcz directory even if crash occurs.
    if (!FLAGS_rpcz_keep_span_db) {
        butil::FileEnumerator dirs(butil::FilePath(FLAGS_rpcz_database_dir), false,
                                   butil::FileEnumerator::DIRECTORIES, "[0-9]*.[0-9]*.[0-9]*");
        for (auto name = dirs.Next(); !name.empty(); name = dirs.Next()) {
            butil::DeleteFile(name, true);
        }
    }

    SpanDB local;
    leveldb::Status st;
    char prefix[64];
    time_t rawtime;
    time(&rawtime);
    struct tm lt_buf;
    struct tm* timeinfo = localtime_r(&rawtime, &lt_buf);
    const size_t nw = strftime(prefix, sizeof(prefix),
                               "/%Y%m%d.%H%M%S", timeinfo);
    const int nw2 = snprintf(prefix + nw, sizeof(prefix) - nw, ".%d",
                             getpid());
    leveldb::Options options;
    options.create_if_missing = true;
    options.error_if_exists = true;

    local.id_db_name.append(FLAGS_rpcz_database_dir);
    local.id_db_name.append(prefix, nw + nw2);
    // Create the dir first otherwise leveldb fails.
    butil::File::Error error;
    const butil::FilePath dir(local.id_db_name);
    if (!butil::CreateDirectoryAndGetError(dir, &error)) {
        LOG(ERROR) << "Fail to create directory=`" << dir.value() << ", "
                   << error;
        return nullptr;
    }

    local.id_db_name.append("/id.db");
    st = leveldb::DB::Open(options, local.id_db_name.c_str(), &local.id_db);
    if (!st.ok()) {
        LOG(ERROR) << "Fail to open id_db: " << st.ToString();
        return nullptr;
    }

    local.time_db_name.append(FLAGS_rpcz_database_dir);
    local.time_db_name.append(prefix, nw + nw2);
    local.time_db_name.append("/time.db");
    st = leveldb::DB::Open(options, local.time_db_name.c_str(), &local.time_db);
    if (!st.ok()) {
        LOG(ERROR) << "Fail to open time_db: " << st.ToString();
        return nullptr;
    }
    SpanDB* db = new SpanDB;
    LOG(INFO) << "Opened " << local.id_db_name << " and "
               << local.time_db_name;
    Swap(local, *db);
    return db;
}

leveldb::Status SpanDB::Index(std::shared_ptr<const Span> span, std::string* value_buf) {
    leveldb::WriteOptions options;
    options.sync = false;

    leveldb::Status st;

    // NOTE: Writing into time_db before id_db so that if the second write
    // fails, the entry in time_db will be finally removed when it's out
    // of time window.

    const int64_t start_time = span->GetStartRealTimeUs();
    const int64_t latency_us = span->GetEndRealTimeUs() - start_time;
    // if latency_us < FLAGS_rpcz_save_span_min_latency_us, don't save this span
    if (latency_us < FLAGS_rpcz_save_span_min_latency_us) {
        return leveldb::Status::OK();
    }
    BriefSpan brief;
    brief.set_trace_id(span->trace_id());
    brief.set_span_id(span->span_id());
    brief.set_log_id(span->log_id());
    brief.set_type(span->type());
    brief.set_error_code(span->error_code());
    brief.set_request_size(span->request_size());
    brief.set_response_size(span->response_size());
    brief.set_start_real_us(start_time);
    brief.set_latency_us(latency_us);
    brief.set_full_method_name(span->full_method_name());
    if (!brief.SerializeToString(value_buf)) {
        return leveldb::Status::InvalidArgument(
            leveldb::Slice("Fail to serialize BriefSpan"));
    }
    // We need to make the time monotonic otherwise if older entries are
    // overwritten by newer ones, entries in id_db associated with the older
    // entries are not evicted. Surely we can call DB::Get() before Put(), but
    // that would be too slow due to the storage model of leveldb. One feasible
    // method is to maintain recent window of keys to time_db, when there's a
    // conflict before Put(), try key+1us until an unused time is found. The
    // window could be 5~10s. However this method needs a std::map(slow) or
    // hashmap+queue(more memory: remember that we're just a framework), and
    // this method can't guarantee no duplication when real time goes back
    // significantly.
    // Since the time to this method is ALMOST in ascending order, we use a
    // very simple strategy: if the time is not greater than last-time, set
    // it to be last-time + 1us. This works when time goes back because the
    // real time is at least 1000000 / FLAGS_rpcz_max_span_per_second times faster
    // and it will finally catch up with our time key. (provided the flag
    // is less than 1000000).
    int64_t time_key = start_time;
    if (time_key <= g_last_time_key) {
        time_key = g_last_time_key + 1;
    }
    g_last_time_key = time_key;
    uint32_t time_data[2];
    ToBigEndian(time_key, time_data);
    st = time_db->Put(options,
                      leveldb::Slice((char*)time_data, sizeof(time_data)),
                      leveldb::Slice(value_buf->data(), value_buf->size()));
    if (!st.ok()) {
        return st;
    }

    uint32_t key_data[4];
    ToBigEndian(span->trace_id(), key_data);
    ToBigEndian(span->span_id(), key_data + 2);
    leveldb::Slice key((char*)key_data, sizeof(key_data));
    RpczSpan value_proto;
    Span2Proto(span.get(), &value_proto);

    std::vector<std::shared_ptr<const Span>> all_child_spans;

    std::function<void(std::shared_ptr<const Span>)> collect_all_spans =
        [&](std::shared_ptr<const Span> current_span) {
            if (!current_span) {
                return;
            }

            std::vector<std::shared_ptr<const Span>> children;
            {
                BAIDU_SCOPED_LOCK(current_span->_client_list_spinlock);
                children.reserve(current_span->_client_list.size());
                for (const auto& child_span : current_span->_client_list) {
                    if (child_span) {
                        children.push_back(child_span);
                    }
                }
            }

            for (const auto& child : children) {
                collect_all_spans(child);
            }

            all_child_spans.push_back(current_span);
        };

    collect_all_spans(span);

    // Traverse in reverse order and insert child <span> elements.
    // Only collect ended spans to avoid race conditions - active spans may still
    // be modified by other threads, which could lead to inconsistent data when
    // serializing to database.
    for (auto it = all_child_spans.rbegin(); it != all_child_spans.rend(); ++it) {
        if (*it && it->get() != span.get() && !(*it)->is_active() &&
            (*it)->try_mark_submitted()) {
            RpczSpan* child_proto = value_proto.add_client_spans();
            Span2Proto((*it).get(), child_proto);
        }
    }
    if (!value_proto.SerializeToString(value_buf)) {
        return leveldb::Status::InvalidArgument(
            leveldb::Slice("Fail to serialize RpczSpan"));
    }
    leveldb::Slice value(value_buf->data(), value_buf->size());
    st = id_db->Put(options, key, value);
    return st;
}

// NOTE: may take more than 100ms
leveldb::Status SpanDB::RemoveSpansBefore(int64_t tm) {
    if (id_db == nullptr || time_db == nullptr) {
        return leveldb::Status::InvalidArgument(leveldb::Slice("NULL param"));
    }
    leveldb::Status rc;
    leveldb::WriteOptions options;
    options.sync = false;
    leveldb::Iterator* it = time_db->NewIterator(leveldb::ReadOptions());
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
        if (it->key().size() != 8) {
            LOG(ERROR) << "Invalid key size: " << it->key().size();
            continue;
        }
        const int64_t realtime =
            ToLittleEndian((const uint32_t*)it->key().data());
        if (realtime >= tm) {  // removal is done.
            break;
        }
        BriefSpan brief;
        if (brief.ParseFromArray(it->value().data(), it->value().size())) {
            uint32_t key_data[4];
            ToBigEndian(brief.trace_id(), key_data);
            ToBigEndian(brief.span_id(), key_data + 2);
            leveldb::Slice key((char*)key_data, sizeof(key_data));
            rc = id_db->Delete(options, key);
            if (!rc.ok()) {
                LOG(ERROR) << "Fail to delete from id_db";
                break;
            }
        } else {
            LOG(ERROR) << "Fail to parse value";
        }
        rc = time_db->Delete(options, it->key());
        if (!rc.ok()) {
            LOG(ERROR) << "Fail to delete from time_db";
            break;
        }
    }
    delete it;
    return rc;
}

// Write span into leveldb.
void Span::dump_to_db() {
    // This must outlive all locals, including the local DB reference: shutdown
    // must wait for both persistence and any resulting DB destruction.
    BAIDU_SCOPED_LOCK(g_span_dump_mutex);
    {
        BAIDU_SCOPED_LOCK(g_span_db_mutex);
        if (g_span_ending) {
            return;
        }
    }
    StartIndexingIfNeeded();

    std::string value_buf;

    butil::intrusive_ptr<SpanDB> db;
    if (GetSpanDB(&db) != 0) {
        // Own the DB before publishing it. If shutdown started during Open(),
        // the rejected DB is released before we leave the dump mutex.
        db.reset(SpanDB::Open());
        if (!db) {
            LOG(WARNING) << "Fail to open SpanDB";
            return;
        }
        if (!ResetSpanDB(db.get())) {
            return;
        }
    }

    leveldb::Status st = db->Index(shared_from_this(), &value_buf);
    if (!st.ok()) {
        LOG(WARNING) << st.ToString();
        if (st.IsNotFound() || st.IsIOError() || st.IsCorruption()) {
            ResetSpanDB(nullptr);
            return;
        }
    }

    // Remove old spans
    const int64_t now = butil::gettimeofday_us();
    if (now > g_last_delete_tm + SPAN_DELETE_INTERVAL_US) {
        g_last_delete_tm = now;
        leveldb::Status st = db->RemoveSpansBefore(
            now - FLAGS_rpcz_keep_span_seconds * 1000000L);
        if (!st.ok()) {
            LOG(ERROR) << st.ToString();
            if (st.IsNotFound() || st.IsIOError() || st.IsCorruption()) {
                ResetSpanDB(nullptr);
                return;
            }
        }
    }
}

// ========== SpanContainer ============

// Destroy the span container without persisting to database.
// This is called in abnormal scenarios:
// 1. When the pending sample queue is full (to prevent memory explosion)
// 2. When grab_thread hasn't run for too long (system overload)
// In these cases, we discard the span quickly without expensive I/O.
void SpanContainer::destroy() {
    delete this;
}

// The round parameter is required by bvar::Collected interface but unused here.
// Other implementations (e.g., SampledRequest in rpc_dump.cpp) use it to detect
// new batches and trigger per-round operations like reloading gflags or switching
// output files. SpanContainer doesn't need batch-level operations since it writes
// directly to leveldb without buffering or configuration reloading.
void SpanContainer::dump_and_destroy(size_t round) {
    if (_span) {
        _span->dump_to_db();
    }
    destroy();
}

void SpanContainer::submit(int64_t cpuwide_us) {
    bvar::Collected::submit(cpuwide_us);
}

bvar::CollectorSpeedLimit* SpanContainer::speed_limit() {
    if (_span) {
        return _span->speed_limit();
    }
    return nullptr;
}

// =====================================

int FindSpan(uint64_t trace_id, uint64_t span_id, RpczSpan* response) {
    butil::intrusive_ptr<SpanDB> db;
    if (GetSpanDB(&db) != 0) {
        return -1;
    }
    uint32_t key_data[4];
    ToBigEndian(trace_id, key_data);
    ToBigEndian(span_id, key_data + 2);
    leveldb::Slice key((char*)key_data, sizeof(key_data));
    std::string value;
    leveldb::Status st = db->id_db->Get(leveldb::ReadOptions(), key, &value);
    if (!st.ok()) {
        return -1;
    }
    if (!response->ParseFromString(value)) {
        LOG(ERROR) << "Fail to parse from the value";
        return -1;
    }
    return 0;
}

void FindSpans(uint64_t trace_id, std::deque<RpczSpan>* out) {
    out->clear();
    butil::intrusive_ptr<SpanDB> db;
    if (GetSpanDB(&db) != 0) {
        return;
    }
    leveldb::Iterator* it = db->id_db->NewIterator(leveldb::ReadOptions());
    uint32_t key_data[4];
    ToBigEndian(trace_id, key_data);
    ToBigEndian(0, key_data + 2);
    leveldb::Slice key((char*)key_data, sizeof(key_data));
    for (it->Seek(key); it->Valid(); it->Next()) {
        if (it->key().size() != sizeof(key_data)) {
            LOG(ERROR) << "Invalid key size: " << it->key().size();
            break;
        }
        const uint64_t stored_trace_id =
            ToLittleEndian((const uint32_t*)it->key().data());
        if (trace_id != stored_trace_id) {
            break;
        }
        RpczSpan span;
        if (span.ParseFromArray(it->value().data(), it->value().size())) {
            out->push_back(span);
        } else {
            LOG(ERROR) << "Fail to parse from value";
        }
    }
    delete it;
}

void ListSpans(int64_t starting_realtime, size_t max_scan,
               std::deque<BriefSpan>* out, SpanFilter* filter) {
    out->clear();
    butil::intrusive_ptr<SpanDB> db;
    if (GetSpanDB(&db) != 0) {
        return;
    }
    leveldb::Iterator* it = db->time_db->NewIterator(leveldb::ReadOptions());
    uint32_t time_data[2];
    ToBigEndian(starting_realtime, time_data);
    leveldb::Slice key((char*)time_data, sizeof(time_data));
    it->Seek(key);
    if (!it->Valid()) {
        it->SeekToLast();
    }
    BriefSpan brief;
    size_t nscan = 0;
    for (; nscan < max_scan && it->Valid(); it->Prev()) {
        const int64_t key_tm = ToLittleEndian((const uint32_t*)it->key().data());
        // May have some bigger time at the beginning, because leveldb returns
        // keys >= starting_realtime.
        if (key_tm > starting_realtime) {
            continue;
        }
        brief.Clear();
        if (brief.ParseFromArray(it->value().data(), it->value().size())) {
            if (nullptr == filter || filter->Keep(brief)) {
                out->push_back(brief);
            }
            // We increase the count no matter filter passed or not to avoid
            // scaning too many entries.
            ++nscan;
        } else {
            LOG(ERROR) << "Fail to parse from value";
        }
    }
    delete it;
}

void DescribeSpanDB(std::ostream& os) {
    butil::intrusive_ptr<SpanDB> db;
    if (GetSpanDB(&db) != 0) {
        return;
    }

    if (db->id_db != nullptr) {
        std::string val;
        if (db->id_db->GetProperty(leveldb::Slice("leveldb.stats"), &val)) {
            os << "[ " << db->id_db_name << " ]\n" << val;
        }
        if (db->id_db->GetProperty(leveldb::Slice("leveldb.sstables"), &val)) {
            os << '\n' << val;
        }
    }
    os << '\n';
    if (db->time_db != nullptr) {
        std::string val;
        if (db->time_db->GetProperty(leveldb::Slice("leveldb.stats"), &val)) {
            os << "[ " << db->time_db_name << " ]\n" << val;
        }
        if (db->time_db->GetProperty(leveldb::Slice("leveldb.sstables"), &val)) {
            os << '\n' << val;
        }
    }
}

} // namespace brpc
