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


#include <cerrno>
#include <limits>
#include "butil/logging.h"
#include "butil/string_printf.h"
#include "brpc/redis_reply.h"
#include "gflags/gflags.h"

namespace brpc {

DEFINE_int32(redis_max_allocation_size, 64 * 1024 * 1024, 
             "Maximum memory allocation size in bytes for a single redis request or reply (64MB by default)");
DEFINE_int32(redis_max_reply_depth, 128,
             "Maximum nesting depth for redis array replies");

//BAIDU_CASSERT(sizeof(RedisReply) == 24, size_match);
const int RedisReply::npos = -1;

// Charge `need' payload bytes of a string to the per-reply budget kept in
// `used_bytes'. Returns false if the budget would be exceeded, in which case
// nothing is charged. The arena rounds each string up to 8 bytes; that padding
// is not charged so that a string of exactly -redis_max_allocation_size bytes
// stays valid, as the per-string checks allow, and it is bounded
// constant-factor overhead.
static bool ChargeReplyAllocation(uint32_t* used_bytes, uint64_t need) {
    if (FLAGS_redis_max_allocation_size > 0 &&
        (uint64_t)*used_bytes + need >
            (uint64_t)FLAGS_redis_max_allocation_size) {
        LOG(ERROR) << "accumulated reply allocation exceeds max allocation "
                      "size! max=" << FLAGS_redis_max_allocation_size
                   << ", already=" << *used_bytes << ", requesting=" << need;
        return false;
    }
    *used_bytes += need;
    return true;
}

const char* RedisReplyTypeToString(RedisReplyType type) {
    switch (type) {
    case REDIS_REPLY_STRING: return "string";
    case REDIS_REPLY_ARRAY: return "array";
    case REDIS_REPLY_INTEGER: return "integer";
    case REDIS_REPLY_NIL: return "nil";
    case REDIS_REPLY_STATUS: return "status";
    case REDIS_REPLY_ERROR: return "error";
    default: return "unknown redis type";
    }
}

bool RedisReply::SerializeTo(butil::IOBufAppender* appender) {
    switch (_type) {
        case REDIS_REPLY_ERROR:
            // fall through
        case REDIS_REPLY_STATUS:
            appender->push_back((_type == REDIS_REPLY_ERROR)? '-' : '+');
            if (_length < (int)sizeof(_data.short_str)) {
                appender->append(_data.short_str, _length);
            } else {
                appender->append(_data.long_str, _length);
            }
            appender->append("\r\n", 2);
            return true;
        case REDIS_REPLY_INTEGER:
            appender->push_back(':');
            appender->append_decimal(_data.integer);
            appender->append("\r\n", 2);
            return true;
        case REDIS_REPLY_STRING:
            appender->push_back('$');
            appender->append_decimal(_length);
            appender->append("\r\n", 2);
            if (_length != npos) {
                if (_length < (int)sizeof(_data.short_str)) {
                    appender->append(_data.short_str, _length);
                } else {
                    appender->append(_data.long_str, _length);
                }
                appender->append("\r\n", 2);
            }
            return true;
        case REDIS_REPLY_ARRAY:
            appender->push_back('*');
            appender->append_decimal(_length);
            appender->append("\r\n", 2);
            if (_length != npos) {
                for (int i = 0; i < _length; ++i) {
                    if (!_data.array.replies[i].SerializeTo(appender)) {
                        return false;
                    }
                }
            }
            return true;
        case REDIS_REPLY_NIL:
            LOG(ERROR) << "Do you forget to call SetXXX()?";
            return false;
    }
    CHECK(false) << "unknown redis type=" << _type;
    return false;
}

ParseError RedisReply::ConsumePartialIOBuf(butil::IOBuf& buf) {
    // `used_bytes' accumulates the arena bytes charged to
    // -redis_max_allocation_size for this reply. It is shared by the whole
    // reply tree so that nested arrays draw from one budget instead of each
    // getting a full one (which multiplied the cap by nesting depth). When
    // the parsing suspends, the count is saved in the root array and restored
    // on resume, otherwise a peer could reset the budget by withholding data.
    uint32_t used_bytes = 0;
    ParseError err = ConsumePartialIOBuf(buf, 0, &used_bytes);
    if (err != PARSE_OK && _type == REDIS_REPLY_ARRAY &&
        _data.array.last_index >= 0) {
        // The parsing suspends on sub replies, remember the budget for resume.
        _data.array.used_bytes = used_bytes;
    }
    return err;
}

ParseError RedisReply::ConsumePartialIOBuf(butil::IOBuf& buf, int depth,
                                           uint32_t* used_bytes) {
    if (depth > FLAGS_redis_max_reply_depth) {
        LOG(ERROR) << "redis reply exceeds max depth! max="
                   << FLAGS_redis_max_reply_depth << ", actually=" << depth;
        return PARSE_ERROR_ABSOLUTELY_WRONG;
    }
    if (_type == REDIS_REPLY_ARRAY && _data.array.last_index >= 0) {
        if (depth == 0) {
            // Resuming the root array of a suspended reply: restore the
            // budget charged by previous calls.
            *used_bytes = _data.array.used_bytes;
        }
        // The parsing was suspended while parsing sub replies,
        // continue the parsing.
        RedisReply* subs = (RedisReply*)_data.array.replies;
        for (int i = _data.array.last_index; i < _length; ++i) {
            ParseError err = subs[i].ConsumePartialIOBuf(buf, depth + 1,
                                                         used_bytes);
            if (err != PARSE_OK) {
                return err;
            }
            ++_data.array.last_index;
        }
        // We've got an intact reply. reset the index.
        _data.array.last_index = -1;
        return PARSE_OK;
    }

    // Notice that all branches returning PARSE_ERROR_NOT_ENOUGH_DATA must not change `buf'.
    const char* pfc = (const char*)buf.fetch1();
    if (pfc == nullptr) {
        return PARSE_ERROR_NOT_ENOUGH_DATA;
    }
    const char fc = *pfc;  // first character
    switch (fc) {
    case '-':   // Error          "-<message>\r\n"
    case '+': { // Simple String  "+<string>\r\n"
        butil::IOBuf str;
        if (buf.cut_until(&str, "\r\n") != 0) {
            const size_t len = buf.size();
            if (len > std::numeric_limits<uint32_t>::max()) {
                LOG(ERROR) << "simple string is too long! max length=2^32-1,"
                              " actually=" << len;
                return PARSE_ERROR_ABSOLUTELY_WRONG;
            }
            // Enforce the cap while still waiting for CRLF, otherwise a peer
            // that never sends the terminator can grow buf without bound (like
            // RedisCommandParser does for inline commands). buf holds the first
            // char plus the payload so far; allow one extra byte for a boundary
            // '\r' whose matching '\n' hasn't arrived yet.
            if (FLAGS_redis_max_allocation_size < 0 ||
                len > (size_t)FLAGS_redis_max_allocation_size + 2) {
                LOG(ERROR) << "simple string exceeds max allocation size! max="
                           << FLAGS_redis_max_allocation_size
                           << ", actually=" << len - 1;
                return PARSE_ERROR_ABSOLUTELY_WRONG;
            }
            return PARSE_ERROR_NOT_ENOUGH_DATA;
        }
        const size_t len = str.size() - 1;
        if (FLAGS_redis_max_allocation_size < 0 ||
            len > (size_t)FLAGS_redis_max_allocation_size) {
            LOG(ERROR) << "simple string exceeds max allocation size! max="
                       << FLAGS_redis_max_allocation_size << ", actually=" << len;
            return PARSE_ERROR_ABSOLUTELY_WRONG;
        }
        if (len < sizeof(_data.short_str)) {
            // SSO short strings, including empty string.
            _type = (fc == '-' ? REDIS_REPLY_ERROR : REDIS_REPLY_STATUS);
            _length = len;
            str.copy_to_cstr(_data.short_str, (size_t)-1L, 1/*skip fc*/);
            return PARSE_OK;
        }
        // Charge the payload to the per-reply budget so that an array of
        // individually allowed strings cannot exceed the cap in total.
        if (!ChargeReplyAllocation(used_bytes, len)) {
            return PARSE_ERROR_ABSOLUTELY_WRONG;
        }
        char* d = (char*)_arena->allocate((len/8 + 1)*8);
        if (d == nullptr) {
            LOG(FATAL) << "Fail to allocate string[" << len << "]";
            return PARSE_ERROR_ABSOLUTELY_WRONG;
        }
        CHECK_EQ(len, str.copy_to_cstr(d, (size_t)-1L, 1/*skip fc*/));
        _type = (fc == '-' ? REDIS_REPLY_ERROR : REDIS_REPLY_STATUS);
        _length = len;
        _data.long_str = d;
        return PARSE_OK;
    }
    case '$':   // Bulk String   "$<length>\r\n<string>\r\n"
    case '*':   // Array         "*<size>\r\n<sub-reply1><sub-reply2>..."
    case ':': { // Integer       ":<integer>\r\n"
        char intbuf[32];  // enough for fc + 64-bit decimal + \r\n
        const size_t ncopied = buf.copy_to(intbuf, sizeof(intbuf) - 1);
        intbuf[ncopied] = '\0';
        const size_t crlf_pos = butil::StringPiece(intbuf, ncopied).find("\r\n");
        if (crlf_pos == butil::StringPiece::npos) {  // not enough data
            if (ncopied == sizeof(intbuf) - 1) {
                LOG(ERROR) << "Redis header line is too long for a 64-bit decimal";
                return PARSE_ERROR_ABSOLUTELY_WRONG;
            }
            return PARSE_ERROR_NOT_ENOUGH_DATA;
        }
        if (crlf_pos == 1 ||
            (intbuf[1] != '-' && (intbuf[1] < '0' || intbuf[1] > '9'))) {
            LOG(ERROR) << '`' << butil::StringPiece(intbuf + 1, crlf_pos - 1)
                       << "' is not a valid 64-bit decimal";
            return PARSE_ERROR_ABSOLUTELY_WRONG;
        }
        char* endptr = nullptr;
        errno = 0;
        int64_t value = strtoll(intbuf + 1/*skip fc*/, &endptr, 10);
        if (errno == ERANGE || endptr != intbuf + crlf_pos) {
            LOG(ERROR) << '`' << butil::StringPiece(intbuf + 1, crlf_pos - 1)
                       << "' is not a valid 64-bit decimal";
            return PARSE_ERROR_ABSOLUTELY_WRONG;
        }
        if (fc == ':') {
            buf.pop_front(crlf_pos + 2/*CRLF*/);
            _type = REDIS_REPLY_INTEGER;
            _length = 0;
            _data.integer = value;
            return PARSE_OK;
        } else if (fc == '$') {
            const int64_t len = value;  // `value' is length of the string
            if (len < 0) {  // redis nil
                buf.pop_front(crlf_pos + 2/*CRLF*/);
                _type = REDIS_REPLY_NIL;
                _length = 0;
                _data.integer = 0;
                return PARSE_OK;
            }
            if (len > FLAGS_redis_max_allocation_size) {
                LOG(ERROR) << "bulk string exceeds max allocation size! max=" 
                           << FLAGS_redis_max_allocation_size << ", actually=" << len;
                return PARSE_ERROR_ABSOLUTELY_WRONG;
            }
            // We provide c_str(), thus even if bulk string is started with
            // length, we have to end it with \0.
            if (buf.size() < crlf_pos + 2 + (size_t)len + 2/*CRLF*/) {
                return PARSE_ERROR_NOT_ENOUGH_DATA;
            }
            if ((size_t)len < sizeof(_data.short_str)) {
                // SSO short strings, including empty string.
                _type = REDIS_REPLY_STRING;
                _length = len;
                buf.pop_front(crlf_pos + 2);
                buf.cutn(_data.short_str, len);
                _data.short_str[len] = '\0';
            } else {
                if (!ChargeReplyAllocation(used_bytes, len)) {
                    return PARSE_ERROR_ABSOLUTELY_WRONG;
                }
                char* d = (char*)_arena->allocate((len/8 + 1)*8);
                if (d == nullptr) {
                    LOG(FATAL) << "Fail to allocate string[" << len << "]";
                    return PARSE_ERROR_ABSOLUTELY_WRONG;
                }
                buf.pop_front(crlf_pos + 2/*CRLF*/);
                buf.cutn(d, len);
                d[len] = '\0';
                _type = REDIS_REPLY_STRING;
                _length = len;
                _data.long_str = d;
            }
            char crlf[2];
            buf.cutn(crlf, sizeof(crlf));
            if (crlf[0] != '\r' || crlf[1] != '\n') {
                LOG(ERROR) << "Bulk string is not ended with CRLF";
                return PARSE_ERROR_ABSOLUTELY_WRONG;
            }
            return PARSE_OK;
        } else {
            const int64_t count = value;  // `value' is count of sub replies
            if (count < 0) { // redis nil
                buf.pop_front(crlf_pos + 2/*CRLF*/);
                _type = REDIS_REPLY_NIL;
                _length = 0;
                _data.integer = 0;
                return PARSE_OK;
            }
            if (count == 0) { // empty array
                buf.pop_front(crlf_pos + 2/*CRLF*/);
                _type = REDIS_REPLY_ARRAY;
                _length = 0;
                _data.array.last_index = -1;
                _data.array.replies = nullptr;
                return PARSE_OK;
            }
            int64_t max_count = FLAGS_redis_max_allocation_size < 0
                ? 0
                : FLAGS_redis_max_allocation_size / (int64_t)sizeof(RedisReply);
            if (FLAGS_redis_max_allocation_size < 0 || count > max_count) {
                LOG(ERROR) << "array allocation exceeds max allocation size! max=" 
                           << max_count << ", actually=" << count;
                return PARSE_ERROR_ABSOLUTELY_WRONG;
            }
            // Charge the allocation to the per-reply budget so that nested
            // arrays cannot multiply -redis_max_allocation_size by depth.
            const size_t need = sizeof(RedisReply) * count;
            if (!ChargeReplyAllocation(used_bytes, need)) {
                return PARSE_ERROR_ABSOLUTELY_WRONG;
            }
            // FIXME(gejun): Call allocate_aligned instead.
            RedisReply* subs = (RedisReply*)_arena->allocate(need);
            if (subs == nullptr) {
                LOG(FATAL) << "Fail to allocate RedisReply[" << count << "]";
                return PARSE_ERROR_ABSOLUTELY_WRONG;
            }
            for (int64_t i = 0; i < count; ++i) {
                new (&subs[i]) RedisReply(_arena);
            }
            buf.pop_front(crlf_pos + 2/*CRLF*/);
            _type = REDIS_REPLY_ARRAY;
            _length = count;
            _data.array.replies = subs;

            // Recursively parse sub replies. If any of them fails, it will
            // be continued in next calls by tracking _data.array.last_index.
            _data.array.last_index = 0;
            for (int64_t i = 0; i < count; ++i) {
                ParseError err = subs[i].ConsumePartialIOBuf(buf, depth + 1,
                                                             used_bytes);
                if (err != PARSE_OK) {
                    return err;
                }
                ++_data.array.last_index;
            }
            _data.array.last_index = -1;
            return PARSE_OK;
        }
    }
    default:
        LOG(ERROR) << "Invalid first character=" << (int)fc;
        return PARSE_ERROR_ABSOLUTELY_WRONG;
    }
    return PARSE_ERROR_ABSOLUTELY_WRONG;
}

class RedisStringPrinter {
public:
    RedisStringPrinter(const char* str, size_t length)
        : _str(str, length) {}
    void Print(std::ostream& os) const;
private:
    butil::StringPiece _str;
};

static std::ostream&
operator<<(std::ostream& os, const RedisStringPrinter& printer) {
    printer.Print(os);
    return os;
}

void RedisStringPrinter::Print(std::ostream& os) const {
    size_t flush_start = 0;
    for (size_t i = 0; i < _str.size(); ++i) {
        const char c = _str[i];
        if (c <= 0) { // unprintable chars
            if (i != flush_start) {
                os << butil::StringPiece(_str.data() + flush_start, i - flush_start);
            }
            char buf[8] = "\\u0000";
            uint8_t d1 = ((uint8_t)c) & 0xF;
            uint8_t d2 = ((uint8_t)c) >> 4;
            buf[4] = (d1 < 10 ? d1 + '0' : (d1 - 10) + 'A');
            buf[5] = (d2 < 10 ? d2 + '0' : (d2 - 10) + 'A');
            os << butil::StringPiece(buf, 6);
            flush_start = i + 1;
        } else if (c == '"' || c == '\\') {  // need to escape
            if (i != flush_start) {
                os << butil::StringPiece(_str.data() + flush_start, i - flush_start);
            }
            os << '\\' << c;
            flush_start = i + 1;
        }
    }
    if (flush_start != _str.size()) {
        os << butil::StringPiece(_str.data() + flush_start, _str.size() - flush_start);
    }
}

// Mimic how official redis-cli prints.
void RedisReply::Print(std::ostream& os) const {
    switch (_type) {
    case REDIS_REPLY_STRING:
        os << '"';
        if (_length < (int)sizeof(_data.short_str)) {
            os << RedisStringPrinter(_data.short_str, _length);
        } else {
            os << RedisStringPrinter(_data.long_str, _length);
        }
        os << '"';
        break;
    case REDIS_REPLY_ARRAY:
        os << '[';
        for (int i = 0; i < _length; ++i) {
            if (i != 0) {
                os << ", ";
            }
            _data.array.replies[i].Print(os);
        }
        os << ']';
        break;
    case REDIS_REPLY_INTEGER:
        os << "(integer) " << _data.integer;
        break;
    case REDIS_REPLY_NIL:
        os << "(nil)";
        break;
    case REDIS_REPLY_ERROR:
        os << "(error) ";
        // fall through
    case REDIS_REPLY_STATUS:
        if (_length < (int)sizeof(_data.short_str)) {
            os << RedisStringPrinter(_data.short_str, _length);
        } else {
            os << RedisStringPrinter(_data.long_str, _length);
        }
        break;
    default:
        os << "UnknownType=" << _type;
        break;
    }
}

void RedisReply::CopyFromDifferentArena(const RedisReply& other) {
    _type = other._type;
    _length = other._length;
    switch (_type) {
    case REDIS_REPLY_ARRAY: {
        RedisReply* subs = (RedisReply*)_arena->allocate(sizeof(RedisReply) * _length);
        if (subs == nullptr) {
            LOG(FATAL) << "Fail to allocate RedisReply[" << _length << "]";
            return;
        }
        for (int i = 0; i < _length; ++i) {
            new (&subs[i]) RedisReply(_arena);
        }
        _data.array.last_index = other._data.array.last_index;
        _data.array.used_bytes = other._data.array.used_bytes;
        if (_data.array.last_index > 0) {
            // incomplete state
            for (int i = 0; i < _data.array.last_index; ++i) {
                subs[i].CopyFromDifferentArena(other._data.array.replies[i]);
            }
        } else {
            for (int i = 0; i < _length; ++i) {
                subs[i].CopyFromDifferentArena(other._data.array.replies[i]);
            }
        }
        _data.array.replies = subs;
    }
        break;
    case REDIS_REPLY_INTEGER:
        _data.integer = other._data.integer;
        break;
    case REDIS_REPLY_NIL:
        break;
    case REDIS_REPLY_STRING:
        // fall through
    case REDIS_REPLY_ERROR:
        // fall through
    case REDIS_REPLY_STATUS:
        if (_length < (int)sizeof(_data.short_str)) {
            memcpy(_data.short_str, other._data.short_str, _length + 1);
        } else {
            char* d = (char*)_arena->allocate((_length/8 + 1)*8);
            if (d == nullptr) {
                LOG(FATAL) << "Fail to allocate string[" << _length << "]";
                return;
            }
            memcpy(d, other._data.long_str, _length + 1);
            _data.long_str = d;
        }
        break;
    }
}

void RedisReply::SetArray(int size) {
    if (_type != REDIS_REPLY_NIL) {
        Reset();
    }
    _type = REDIS_REPLY_ARRAY;
    if (size < 0) {
        LOG(ERROR) << "negative size=" << size << " when calling SetArray";
        return;
    } else if (size == 0) {
        _length = 0;
        return;
    }
    RedisReply* subs = (RedisReply*)_arena->allocate(sizeof(RedisReply) * size);
    if (!subs) {
        LOG(FATAL) << "Fail to allocate RedisReply[" << size << "]";
        return;
    }
    for (int i = 0; i < size; ++i) {
        new (&subs[i]) RedisReply(_arena);
    }
    _length = size;
    _data.array.replies = subs;
}

// A simple string and an error are serialized as "+<payload>\r\n" and
// "-<payload>\r\n", without a length prefix, so the payload is constrained
// twice over. RESP forbids a CR or an LF anywhere in these two types, and a
// CRLF in the payload additionally breaks the framing: a reader ends the reply
// at the first CRLF, as ConsumePartialIOBuf does with cut_until(&str, "\r\n"),
// so the bytes behind it are read as a further reply. Map both characters to
// spaces, as redis does in addReplyErrorFormat(). Bulk strings carry a length
// and stay binary-safe.
static void ReplaceCRLFWithSpace(char* d, size_t size) {
    for (size_t i = 0; i < size; ++i) {
        if (d[i] == '\r' || d[i] == '\n') {
            d[i] = ' ';
        }
    }
}

void RedisReply::SetStringImpl(const butil::StringPiece& str, RedisReplyType type) {
    if (_type != REDIS_REPLY_NIL) {
        Reset();
    }
    const size_t size = str.size();
    const bool is_inlined =
        (type == REDIS_REPLY_STATUS || type == REDIS_REPLY_ERROR);
    if (size < sizeof(_data.short_str)) {
        memcpy(_data.short_str, str.data(), size);
        _data.short_str[size] = '\0';
        if (is_inlined) {
            ReplaceCRLFWithSpace(_data.short_str, size);
        }
    } else {
        char* d = (char*)_arena->allocate((size/8 + 1) * 8);
        if (!d) {
            LOG(FATAL) << "Fail to allocate string[" << size << "]";
            return;
        }
        memcpy(d, str.data(), size);
        d[size] = '\0';
        if (is_inlined) {
            ReplaceCRLFWithSpace(d, size);
        }
        _data.long_str = d;
    }
    _type = type;
    _length = size;
}

void RedisReply::FormatStringImpl(const char* fmt, va_list args, RedisReplyType type) {
    va_list copied_args;
    va_copy(copied_args, args);
    char buf[64];
    int ret = vsnprintf(buf, sizeof(buf), fmt, copied_args);
    va_end(copied_args);
    if (ret < 0) {
        LOG(FATAL) << "Fail to vsnprintf into buf=" << (void*)buf << " size=" << sizeof(buf);
        return;
    } else if (ret < (int)sizeof(buf)) {
        return SetStringImpl(butil::StringPiece(buf, ret), type);
    } else {
        std::string str;
        str.reserve(ret + 1);
        butil::string_vappendf(&str, fmt, args);
        return SetStringImpl(str, type);
    }
}

} // namespace brpc
