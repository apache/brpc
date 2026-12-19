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

// iobuf - A non-continuous zero-copied buffer

// Date: Thu Nov 22 13:57:56 CST 2012

// Inlined implementations of some methods defined in iobuf.h

#ifndef BUTIL_IOBUF_INL_H
#define BUTIL_IOBUF_INL_H

#include <utility>
#include "butil/atomicops.h"                // butil::atomic
#include "butil/thread_local.h"             // thread_atexit
#include "butil/logging.h"                  // CHECK, LOG

void* fast_memcpy(void *__restrict dest, const void *__restrict src, size_t n);

namespace butil {

using UserDataDeleter = std::function<void(void*)>;

struct UserBlockExt : IOBuf::MemoryRegistration {
    UserBlockExt(IOBuf::MemoryRegistration registration, UserDataDeleter&& release)
        : MemoryRegistration(registration), deleter(std::move(release)) {}

    UserDataDeleter deleter;
};

bool IsIOBufProfilerSamplable();
void SubmitIOBufSample(IOBuf::Block* block, int64_t ref);

const uint16_t IOBUF_BLOCK_FLAGS_USER_DATA = 1 << 0;
const uint16_t IOBUF_BLOCK_FLAGS_SAMPLED = 1 << 1;
// Valid only with USER_DATA: user_ext() holds explicit MR keys (allowing 0 keys).
// LKEY without RKEY marks the block LOCAL_ONLY and forbids pool rkey fallback.
constexpr uint16_t IOBUF_BLOCK_FLAGS_LKEY = 1 << 2;
constexpr uint16_t IOBUF_BLOCK_FLAGS_RKEY = 1 << 3;
// Signals that an RDMA SEND referencing this block should request prompt completion.
constexpr uint16_t IOBUF_BLOCK_FLAGS_RDMA_RESERVED = 1 << 6;
// Distinct from 0 because UserBlockExt prepends MemoryRegistration before deleter.
constexpr uint16_t IOBUF_BLOCK_ABI_VERSION = 1;

inline ssize_t IOBuf::cut_into_file_descriptor(int fd, size_t size_hint) {
    return pcut_into_file_descriptor(fd, -1, size_hint);
}

inline ssize_t IOBuf::cut_multiple_into_file_descriptor(
    int fd, IOBuf* const* pieces, size_t count) {
    return pcut_multiple_into_file_descriptor(fd, -1, pieces, count);
}

inline int IOBuf::append_user_data(void* data, size_t size, std::function<void(void*)> deleter) {
    return append_user_data_with_meta(data, size, std::move(deleter), 0);
}

inline ssize_t IOPortal::append_from_file_descriptor(int fd, size_t max_count) {
    return pappend_from_file_descriptor(fd, -1, max_count);
}

inline void IOPortal::return_cached_blocks() {
    if (_block) {
        return_cached_blocks_impl(_block);
        _block = nullptr;
    }
}

inline void reset_block_ref(IOBuf::BlockRef& ref) {
    ref.offset = 0;
    ref.length = 0;
    ref.block = nullptr;
}

inline IOBuf::IOBuf() {
    reset_block_ref(_sv.refs[0]);
    reset_block_ref(_sv.refs[1]);
}

inline IOBuf::IOBuf(const Movable& rhs) {
    _sv = rhs.value()._sv;
    new (&rhs.value()) IOBuf;
}

inline void IOBuf::operator=(const Movable& rhs) {
    clear();
    _sv = rhs.value()._sv;
    new (&rhs.value()) IOBuf;
}

inline void IOBuf::operator=(const char* s) {
    clear();
    append(s);
}

inline void IOBuf::operator=(const std::string& s) {
    clear();
    append(s);
}

inline void IOBuf::swap(IOBuf& other) {
    const SmallView tmp = other._sv;
    other._sv = _sv;
    _sv = tmp;
}

inline int IOBuf::cut_until(IOBuf* out, char const* delim) {
    if (*delim) {
        if (!*(delim+1)) {
            return _cut_by_char(out, *delim);
        } else {
            return _cut_by_delim(out, delim, strlen(delim));
        }
    }
    return -1;
}

inline int IOBuf::cut_until(IOBuf* out, const std::string& delim) {
    if (delim.length() == 1UL) {
        return _cut_by_char(out, delim[0]);
    } else if (delim.length() > 1UL) {
        return _cut_by_delim(out, delim.data(), delim.length());
    } else {
        return -1;
    }
}

inline int IOBuf::append(const std::string& s) {
    return append(s.data(), s.length());
}

inline std::string IOBuf::to_string() const {
    std::string s;
    copy_to(&s);
    return s;
}

inline bool IOBuf::empty() const {
    return _small() ? !_sv.refs[0].block : !_bv.nbytes;
}

inline size_t IOBuf::length() const {
    return _small() ?
        (static_cast<size_t>(_sv.refs[0].length) + _sv.refs[1].length) : _bv.nbytes;
}

inline bool IOBuf::_small() const {
    return _bv.magic != BIG_VIEW_MAGIC;
}

inline size_t IOBuf::_ref_num() const {
    return _small()
        ? (!!_sv.refs[0].block + !!_sv.refs[1].block) : _bv.nref;
}

inline IOBuf::BlockRef& IOBuf::_front_ref() {
    return _small() ? _sv.refs[0] : _bv.refs[_bv.start];
}

inline const IOBuf::BlockRef& IOBuf::_front_ref() const {
    return _small() ? _sv.refs[0] : _bv.refs[_bv.start];
}

inline IOBuf::BlockRef& IOBuf::_back_ref() {
    return _small() ? _sv.refs[!!_sv.refs[1].block] : _bv.ref_at(_bv.nref - 1);
}

inline const IOBuf::BlockRef& IOBuf::_back_ref() const {
    return _small() ? _sv.refs[!!_sv.refs[1].block] : _bv.ref_at(_bv.nref - 1);
}

inline IOBuf::BlockRef& IOBuf::_ref_at(size_t i) {
    return _small() ? _sv.refs[i] : _bv.ref_at(i);
}

inline const IOBuf::BlockRef& IOBuf::_ref_at(size_t i) const {
    return _small() ? _sv.refs[i] : _bv.ref_at(i);
}

inline const IOBuf::BlockRef* IOBuf::_pref_at(size_t i) const {
    if (_small()) {
        return i < (size_t)(!!_sv.refs[0].block + !!_sv.refs[1].block) ? &_sv.refs[i] : nullptr;
    } else {
        return i < _bv.nref ? &_bv.ref_at(i) : nullptr;
    }
}

inline bool operator==(const IOBuf::BlockRef& r1, const IOBuf::BlockRef& r2) {
    return r1.offset == r2.offset && r1.length == r2.length &&
        r1.block == r2.block;
}
        
inline bool operator!=(const IOBuf::BlockRef& r1, const IOBuf::BlockRef& r2) {
    return !(r1 == r2);
}

inline void IOBuf::_push_back_ref(const BlockRef& r) {
    if (_small()) {
        return _push_or_move_back_ref_to_smallview<false>(r);
    } else {
        return _push_or_move_back_ref_to_bigview<false>(r);
    }
}

inline void IOBuf::_move_back_ref(const BlockRef& r) {
    if (_small()) {
        return _push_or_move_back_ref_to_smallview<true>(r);
    } else {
        return _push_or_move_back_ref_to_bigview<true>(r);
    }
}

////////////////  IOBufCutter ////////////////
inline size_t IOBufCutter::remaining_bytes() const {
    if (_block) {
        const char* begin = _buf->backing_block(0).data();
        return _buf->size() - (static_cast<const char*>(_data) - begin);
    } else {
        return _buf->size();
    }
}

inline bool IOBufCutter::cut1(void* c) {
    if (_data == _data_end) {
        if (!ensure_readable_ref()) {
            return false;
        }
    }
    *(char*)c = *(const char*)_data;
    _data = (char*)_data + 1;
    return true;
}

inline const void* IOBufCutter::fetch1() {
    if (_data == _data_end) {
        if (!ensure_readable_ref()) {
            return nullptr;
        }
    }
    return _data;
}

inline const void* IOBufCutter::fetch_contiguous_bytes(size_t n) const {
    if (n == 0) {
        return "";
    }
    if (_block) {
        const char* data = static_cast<const char*>(_data);
        const char* end = static_cast<const char*>(_data_end);
        if (n <= static_cast<size_t>(end - data)) {
            return data;
        }
        // An append may have extended this reference in place.
        end = _buf->backing_block(0).end();
        if (data != end) {
            return n <= static_cast<size_t>(end - data) ? data : nullptr;
        }
    }
    const size_t nref = _buf->_ref_num();
    for (size_t i = _block ? 1 : 0; i < nref; ++i) {
        const StringPiece block = _buf->backing_block(i);
        if (!block.empty()) {
            return n <= block.size() ? block.data() : nullptr;
        }
    }
    return nullptr;
}

inline const void* IOBufCutter::fetch(void* aux_buffer, size_t n) const {
    if (n == 0) {
        return aux_buffer;
    }
    if (const void* data = fetch_contiguous_bytes(n)) {
        return data;
    }
    const size_t remaining = remaining_bytes();
    if (n > remaining) {
        return nullptr;
    }
    _buf->copy_to(aux_buffer, n, _buf->size() - remaining);
    return aux_buffer;
}

inline size_t IOBufCutter::copy_to(void* out, size_t n) {
    size_t size = (char*)_data_end - (char*)_data;
    if (n <= size) {
        memcpy(out, _data, n);
        return n;
    }
    return slower_copy_to(out, n);
}

inline size_t IOBufCutter::pop_front(size_t n) {
    const size_t saved_n = n;
    do {
        const size_t size = (char*)_data_end - (char*)_data;
        if (n <= size) {
            _data = (char*)_data + n;
            return saved_n;
        }
        n -= size;
        _data = _data_end;
        if (!ensure_readable_ref()) {
            return saved_n - n;
        }
    } while (true);
}

inline size_t IOBufCutter::cutn(std::string* out, size_t n) {
    if (n == 0) {
        return 0;
    }
    const size_t len = remaining_bytes();
    if (n > len) {
        n = len;
    }
    const size_t old_size = out->size();
    out->resize(out->size() + n);
    return cutn(&(*out)[old_size], n);
}

inline IOBufBytesIterator::IOBufBytesIterator(const butil::IOBuf& buf)
    : _block_begin(nullptr), _block_end(nullptr), _block_count(0),
      _bytes_left(buf.length()), _buf(&buf) {
    try_next_block();
}

inline IOBufBytesIterator::IOBufBytesIterator(const IOBufBytesIterator& it)
    : _block_begin(it._block_begin)
    , _block_end(it._block_end)
    , _block_count(it._block_count)
    , _bytes_left(it._bytes_left)
    , _buf(it._buf) {
}

inline IOBufBytesIterator::IOBufBytesIterator(
    const IOBufBytesIterator& it, size_t bytes_left)
    : _block_begin(it._block_begin)
    , _block_end(it._block_end)
    , _block_count(it._block_count)
    , _bytes_left(bytes_left)
    , _buf(it._buf) {
    //CHECK_LE(_bytes_left, it._bytes_left);
    if (_block_end > _block_begin + _bytes_left) {
        _block_end = _block_begin + _bytes_left;
    }
}

inline void IOBufBytesIterator::try_next_block() {
    if (_bytes_left == 0) {
        return;
    }
    butil::StringPiece s = _buf->backing_block(_block_count++);
    _block_begin = s.data();
    _block_end = s.data() + std::min(s.size(), (size_t)_bytes_left);
}

inline void IOBufBytesIterator::operator++() {
    ++_block_begin;
    --_bytes_left;
    if (_block_begin == _block_end) {
        try_next_block();
    }
}

inline size_t IOBufBytesIterator::copy_and_forward(void* buf, size_t n) {
    size_t nc = 0;
    while (nc < n && _bytes_left != 0) {
        const size_t block_size = _block_end - _block_begin;
        const size_t to_copy = std::min(block_size, n - nc);
        memcpy((char*)buf + nc, _block_begin, to_copy);
        _block_begin += to_copy;
        _bytes_left -= to_copy;
        nc += to_copy;
        if (_block_begin == _block_end) {
            try_next_block();
        }
    }
    return nc;
}

inline size_t IOBufBytesIterator::copy_and_forward(std::string* s, size_t n) {
    bool resized = false;
    if (s->size() < n) {
        resized = true;
        s->resize(n);
    }
    const size_t nc = copy_and_forward(const_cast<char*>(s->data()), n);
    if (nc < n && resized) {
        s->resize(nc);
    }
    return nc;
}

inline size_t IOBufBytesIterator::forward(size_t n) {
    size_t nc = 0;
    while (nc < n && _bytes_left != 0) {
        const size_t block_size = _block_end - _block_begin;
        const size_t to_copy = std::min(block_size, n - nc);
        _block_begin += to_copy;
        _bytes_left -= to_copy;
        nc += to_copy;
        if (_block_begin == _block_end) {
            try_next_block();
        }
    }
    return nc;
}

// Used by max_blocks_per_thread()
bool IsIOBufProfilerEnabled();

namespace iobuf {
void inc_g_nblock();
void dec_g_nblock();

void inc_g_blockmem();
void dec_g_blockmem();

void inc_g_num_hit_tls_threshold();
void dec_g_num_hit_tls_threshold();

// Function pointers to allocate or deallocate memory for a IOBuf::Block
extern void* (*blockmem_allocate)(size_t);
extern void  (*blockmem_deallocate)(void*);

// Fixed-size Appender blocks can exceed a transport's largest pooled block.
// The size argument includes the ordinary block header, as in create_block().
using CreateAppenderBlock = IOBuf::Block* (*)(size_t block_size);
extern CreateAppenderBlock create_appender_block;

// Legacy RDMA callers store a non-zero 32-bit lkey in data_meta; values above
// UINT32_MAX (e.g. 64-bit URMA handles or opaque user metadata) are not RDMA lkeys.
inline uint32_t rdma_lkey_from_meta(uint64_t meta) {
    return meta <= UINT32_MAX ? static_cast<uint32_t>(meta) : 0;
}

} // namespace iobuf

// 32-byte block header with two allocation layouts:
// - Ordinary (!is_user_data()): allocated via blockmem_allocate/deallocate;
//   u.portal_next links cached TLS blocks and data points to trailing payload.
// - User (is_user_data()): malloc'd as [Block][UserBlockExt] (freed via ::free);
//   u.data_meta holds 64-bit metadata and data points to external user memory.
struct IOBuf::Block {
    butil::atomic<int> nshared;
    uint16_t flags;
    uint16_t abi_check;
    uint32_t size;
    uint32_t cap;
    union {
        Block* portal_next;
        uint64_t data_meta;
    } u;
    char* data;

    Block(char* data_in, uint32_t data_size, uint16_t block_flags = 0, uint64_t meta = 0)
        : nshared(1)
        , flags(block_flags)
        , abi_check(IOBUF_BLOCK_ABI_VERSION)
        , size((block_flags & IOBUF_BLOCK_FLAGS_USER_DATA) != 0 ? data_size : 0)
        , cap(data_size)
        , u({nullptr})
        , data(data_in) {
        if (is_user_data()) {
            u.data_meta = meta;
        } else {
            iobuf::inc_g_nblock();
            iobuf::inc_g_blockmem();
        }
        if (is_samplable()) {
            SubmitIOBufSample(this, 1);
        }
    }

    const MemoryRegistration* ext() const {
#ifndef NDEBUG
        check_abi();
#endif
        return is_user_data() ? user_ext() : nullptr;
    }

    UserBlockExt* user_ext() {
        DCHECK(is_user_data());
        return reinterpret_cast<UserBlockExt*>(this + 1);
    }

    const UserBlockExt* user_ext() const {
        DCHECK(is_user_data());
        return reinterpret_cast<const UserBlockExt*>(this + 1);
    }

    uint64_t get_user_meta() const {
#ifndef NDEBUG
        check_abi();
#endif
        return is_user_data() ? u.data_meta : 0;
    }

    Block* portal_next() const {
        CHECK(!is_user_data());
        return u.portal_next;
    }

    void set_portal_next(Block* next) {
        CHECK(!is_user_data());
        u.portal_next = next;
    }

    void check_abi() const {
        if (BAIDU_UNLIKELY(abi_check != IOBUF_BLOCK_ABI_VERSION)) {
            report_incompatible_abi();
        }
    }

    void inc_ref() {
#ifndef NDEBUG
        check_abi();
#endif
        nshared.fetch_add(1, butil::memory_order_relaxed);
        if (sampled()) {
            SubmitIOBufSample(this, 1);
        }
    }
        
    void dec_ref() {
#ifndef NDEBUG
        check_abi();
#endif
        if (sampled()) {
            SubmitIOBufSample(this, -1);
        }
        if (nshared.fetch_sub(1, butil::memory_order_release) == 1) {
            butil::atomic_thread_fence(butil::memory_order_acquire);
            check_abi();
            if (!is_user_data()) {
                iobuf::dec_g_nblock();
                iobuf::dec_g_blockmem();
                this->~Block();
                iobuf::blockmem_deallocate(this);
            } else {
                UserBlockExt* extension = user_ext();
                // Invoke deleter before destroying UserBlockExt so captured owners stay alive.
                extension->deleter(data);
                extension->~UserBlockExt();
                this->~Block();
                free(this);
            }
        }
    }

    int ref_count() const {
        return nshared.load(butil::memory_order_relaxed);
    }

    bool full() const { return size >= cap; }
    size_t left_space() const { return cap - size; }

    bool is_user_data() const {
        return (flags & IOBUF_BLOCK_FLAGS_USER_DATA) != 0;
    }

private:
    void report_incompatible_abi() const;
    bool is_samplable() {
        if (IsIOBufProfilerSamplable()) {
            flags |= IOBUF_BLOCK_FLAGS_SAMPLED;
            return true;
        }
        return false;
    }

    bool sampled() const {
        return (flags & IOBUF_BLOCK_FLAGS_SAMPLED) != 0;
    }
};

#if UINTPTR_MAX == UINT64_MAX
static_assert(offsetof(IOBuf::Block, u) == 16 && offsetof(IOBuf::Block, data) == 24,
              "Unexpected IOBuf block header offsets");
static_assert(sizeof(IOBuf::Block) == 32, "Unexpected IOBuf block header size");
#endif

static_assert(sizeof(IOBuf::Block) % alignof(UserBlockExt) == 0,
              "User block header must align the following extension");

namespace iobuf {
inline bool is_valid_user_block_size(size_t size) {
    return size != 0 && size <= IOBuf::MAX_USER_DATA_SIZE;
}

IOBuf::Block* create_user_block(void* data, size_t size, UserDataDeleter&& deleter,
                                IOBuf::MemoryRegistration registration, uint16_t flags, uint64_t meta);

struct TLSData {
    // Head of the TLS block chain.
    IOBuf::Block* block_head;
    
    // Number of TLS blocks
    int num_blocks;
    
    // True if the remote_tls_block_chain is registered to the thread.
    bool registered;
};

// Max number of blocks in each TLS. This is a soft limit namely
// release_tls_block_chain() may exceed this limit sometimes.
const int MAX_BLOCKS_PER_THREAD = 8;

inline int max_blocks_per_thread() {
    // If IOBufProfiler is enabled, do not cache blocks in TLS.
    return IsIOBufProfilerEnabled() ? 0 : MAX_BLOCKS_PER_THREAD;
}

TLSData* get_g_tls_data();
void remove_tls_block_chain();

IOBuf::Block* acquire_tls_block();

// Return one block to TLS.
inline void release_tls_block(IOBuf::Block* b) {
    if (!b) {
        return;
    }
    TLSData *tls_data = get_g_tls_data();
    if (b->full()) {
        b->dec_ref();
    } else if (tls_data->num_blocks >= max_blocks_per_thread()) {
        b->dec_ref();
        // g_num_hit_tls_threshold.fetch_add(1, butil::memory_order_relaxed);
        inc_g_num_hit_tls_threshold();
    } else {
        b->set_portal_next(tls_data->block_head);
        tls_data->block_head = b;
        ++tls_data->num_blocks;
        if (!tls_data->registered) {
            tls_data->registered = true;
            butil::thread_atexit(remove_tls_block_chain);
        }
    }
}

inline IOBuf::Block* create_block(size_t block_size) {
    if (block_size <= sizeof(IOBuf::Block)) {
        errno = EINVAL;
        return nullptr;
    }
    if (block_size > 0xFFFFFFFFULL) {
        LOG(FATAL) << "block_size=" << block_size << " is too large";
        return nullptr;
    }
    char* mem = (char*)iobuf::blockmem_allocate(block_size);
    if (mem == nullptr) {
        return nullptr;
    }
    return new (mem) IOBuf::Block(mem + sizeof(IOBuf::Block), block_size - sizeof(IOBuf::Block));
}

inline IOBuf::Block* create_block() {
    return create_block(butil::GetDefaultBlockSize());
}

void* cp(void *__restrict dest, const void *__restrict src, size_t n);

};  // namespace iobuf;

/////////////// IOBufAppender /////////////////
inline IOBufAppender::IOBufAppender()
    : _data(nullptr)
    , _data_end(nullptr)
    , _zc_stream(&_buf) {
}

inline IOBufAppender::IOBufAppender(Options options) : IOBufAppender() {
    if (options.block_allocator && options.block_size == 0) {
        options.block_size = GetDefaultBlockSize() - sizeof(IOBuf::Block);
    }
    if (options.block_size > IOBuf::MAX_USER_DATA_SIZE) {
        options.block_size = IOBuf::MAX_USER_DATA_SIZE;
    }
    _options = std::move(options);
}

inline IOBufAppender::IOBufAppender(IOBufAppender&& other) noexcept : IOBufAppender() {
    swap(other);
}

inline IOBufAppender& IOBufAppender::operator=(IOBufAppender&& other) noexcept {
    IOBufAppender incoming(std::move(other));
    swap(incoming);
    return *this;
}

inline void IOBufAppender::swap(IOBufAppender& other) noexcept {
    std::swap(_data, other._data);
    std::swap(_data_end, other._data_end);
    _buf.swap(other._buf);
    // Each stream stays bound to its own _buf. Its current block reference
    // and byte count follow the buffered data.
    std::swap(_zc_stream._cur_block, other._zc_stream._cur_block);
    std::swap(_zc_stream._byte_count, other._zc_stream._byte_count);
    std::swap(_options, other._options);
}

inline int IOBufAppender::append(const void* src, size_t n) {
    while (n != 0) {
        if (_data == _data_end && add_block() != 0) {
            return -1;
        }
        size_t space = static_cast<char*>(_data_end) - static_cast<char*>(_data);
        size_t count = std::min(n, space);
        memcpy(_data, src, count);
        _data = static_cast<char*>(_data) + count;
        src = static_cast<const char*>(src) + count;
        n -= count;
    }
    return 0;
}

inline int IOBufAppender::append(const StringPiece& str) {
    return append(str.data(), str.size());
}

inline int IOBufAppender::append_decimal(long d) {
    char buf[24];  // enough for decimal 64-bit integers
    size_t n = sizeof(buf);
    bool negative = false;
    if (d < 0) {
        negative = true;
        d = -d;
    }
    do {
        long q = d / 10;
        buf[--n] = d - q * 10 + '0';
        d = q;
    } while (d);
    if (negative) {
        buf[--n] = '-';
    }
    return append(buf + n, sizeof(buf) - n);
}

inline int IOBufAppender::push_back(char c) {
    if (_data == _data_end) {
        if (add_block() != 0) {
            return -1;
        }
    }
    char* p = (char*)_data;
    *p = c;
    _data = p + 1;
    return 0;
}

inline IOBuf& IOBufAppender::buf() {
    shrink();
    return _buf;
}

inline void IOBufAppender::move_to(IOBuf& target) {
    target = IOBuf::Movable(buf());
}

inline int IOBufAppender::add_block() {
    if (_options.block_size != 0) {
        return add_sized_block();
    }
    int size = 0;
    if (_zc_stream.Next(&_data, &size)) {
        _data_end = (char*)_data + size;
        return 0;
    }
    _data = nullptr;
    _data_end = nullptr;
    return -1;
}

inline int IOBufAppender::add_sized_block() {
    _data = _data_end = nullptr;
    size_t size = _options.block_size;
    if (_options.block_allocator) {
        IOBuf block;
        void* data = _options.block_allocator(size, &block);
        if (data == nullptr) {
            // Safe to switch modes: prior sized blocks are already full (_data == _data_end),
            // so shrink() will never call _zc_stream.BackUp() on a sized block.
            _options = Options();
            return add_block();
        }
        StringPiece bytes = block.backing_block(0);
        if (bytes.data() != data || bytes.size() != size || block.size() != size) {
            errno = EINVAL;
            return -1;
        }
        _buf.append(block.movable());
        _data = data;
    } else {
        IOBuf::Block* block = iobuf::create_appender_block(sizeof(IOBuf::Block) + size);
        if (block == nullptr) {
            return -1;
        }
        block->size = block->cap;
        _buf._move_back_ref({0, block->cap, block});
        _data = block->data;
    }
    _data_end = static_cast<char*>(_data) + size;
    return 0;
}

inline void IOBufAppender::shrink() {
    if (_data != _data_end) {
        size_t unused = (char*)_data_end - (char*)_data;
        if (_options.block_size != 0) {
            _buf.pop_back(unused);
        } else {
            _zc_stream.BackUp(unused);
        }
    }
    _data = _data_end = nullptr;
}

}  // namespace butil

#endif  // BUTIL_IOBUF_INL_H
