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

#include <cctype>
#include <limits>
#include <vector>

#include "butil/logging.h"
#include "brpc/log.h"
#include "brpc/redis_command.h"
#include "gflags/gflags.h"

namespace {

const size_t CTX_WIDTH = 5;
const size_t CRLF_NOT_FOUND = (size_t)-1;

size_t FindCRLF(const butil::IOBuf& buf, size_t max_scan_size) {
    butil::IOBufBytesIterator it(buf);
    bool prev_cr = false;
    size_t pos = 0;
    while (it && pos < max_scan_size) {
        const char c = static_cast<char>(*it);
        if (prev_cr && c == '\n') {
            return pos - 1;
        }
        prev_cr = (c == '\r');
        ++it;
        ++pos;
    }
    return CRLF_NOT_FOUND;
}

} // namespace

namespace brpc {

DECLARE_int32(redis_max_allocation_size);

// Much faster than snprintf(..., "%lu", d);
inline size_t AppendDecimal(char* outbuf, unsigned long d) {
    char buf[24];  // enough for decimal 64-bit integers
    size_t n = sizeof(buf);
    do {
        const unsigned long q = d / 10;
        buf[--n] = d - q * 10 + '0';
        d = q;
    } while (d);
    fast_memcpy(outbuf, buf + n, sizeof(buf) - n);
    return sizeof(buf) - n;
}

// This function is the hotspot of RedisCommandFormatV() when format is
// short or does not have many %. In a 100K-time call to formating of
// "GET key1", the time spent on RedisRequest.AddCommand() are ~700ns
// vs. ~400ns while using snprintf() vs. AppendDecimal() respectively.
inline void AppendHeader(butil::IOBuf& buf, char fc, unsigned long value) {
    char header[32];
    header[0] = fc;
    size_t len = AppendDecimal(header + 1, value);
    header[len + 1] = '\r';
    header[len + 2] = '\n';
    buf.append(header, len + 3);
}

inline int AppendHeader(butil::IOBufAppender& buf, char fc,
                        unsigned long value) {
    char header[32];
    header[0] = fc;
    size_t len = AppendDecimal(header + 1, value);
    header[len + 1] = '\r';
    header[len + 2] = '\n';
    return buf.append(header, len + 3);
}

static int FlushComponent(butil::IOBufAppender* out, std::string* compbuf,
                          int* ncomp) {
    if (AppendHeader(*out, '$', compbuf->size()) != 0 ||
        out->append(compbuf->data(), compbuf->size()) != 0 ||
        out->append("\r\n", 2) != 0) {
        return -1;
    }
    compbuf->clear();
    ++*ncomp;
    return 0;
}

inline butil::Status AppendFailed() {
    return butil::Status(ENOMEM, "Fail to append Redis command");
}

// Support hiredis-style format, namely everything is same with printf except
// that %b corresponds to binary-data + length. Notice that we can't use
// %.*s (printf built-in) which ends scaning at \0 and is not binary-safe.
// Some code is copied or modified from redisvFormatCommand() in
// https://github.com/redis/hiredis/blob/master/hiredis.c to keep close
// compatibility with hiredis.
butil::Status
RedisCommandFormatV(butil::IOBuf* outbuf, const char* fmt, va_list ap) {
    if (outbuf == nullptr || fmt == nullptr) {
        return butil::Status(EINVAL, "Param[outbuf] or [fmt] is NULL");
    }
    const size_t fmt_len = strlen(fmt);
    butil::IOBufAppender nocount_buf;
    std::string compbuf;  // A component
    compbuf.reserve(fmt_len + 16);
    const char* c = fmt;
    int ncomponent = 0;
    char quote_char = 0;
    const char* quote_pos = fmt;
    int nargs = 0;
    // Set after consuming %s/%b so that an empty arg still forms a component
    // (e.g. "set key %b" with an empty value must emit 3 components, not 2).
    bool format_arg_in_comp = false;
    for (; *c; ++c) {
        if (*c != '%' || c[1] == '\0') {
            if (*c == ' ') {
                if (quote_char) {
                    compbuf.push_back(*c);
                } else if (!compbuf.empty() || format_arg_in_comp) {
                    if (FlushComponent(&nocount_buf, &compbuf, &ncomponent) != 0) {
                        return AppendFailed();
                    }
                    format_arg_in_comp = false;
                }
            } else if (*c == '"' || *c == '\'') {  // Check quotation.
                if (!quote_char) {  // begin quote
                    quote_char = *c;
                    quote_pos = c;
                    if (!compbuf.empty() || format_arg_in_comp) {
                        if (FlushComponent(&nocount_buf, &compbuf, &ncomponent) != 0) {
                            return AppendFailed();
                        }
                        format_arg_in_comp = false;
                    }
                } else if (quote_char == *c) {
                    const char last_char = (compbuf.empty() ? 0 : compbuf.back());
                    if (last_char == '\\') {
                        // Even if the preceding chars are two consecutive backslashes
                        // (\\), still do the escaping, which is the behavior of
                        // official redis-cli.
                        compbuf.pop_back();
                        compbuf.push_back(*c);
                    } else { // end quote
                        quote_char = 0;
                        if (FlushComponent(&nocount_buf, &compbuf, &ncomponent) != 0) {
                            return AppendFailed();
                        }
                        format_arg_in_comp = false;
                    }
                } else {
                    compbuf.push_back(*c);
                }
            } else {
                compbuf.push_back(*c);
            }
        } else {
            const char* arg;
            size_t size;

            switch(c[1]) {
            case 's':
                // Most callers pass const char* (c_str()/data()); reading as
                // const char* matches them exactly. char* is ABI-identical to
                // const char*, so mutable callers stay correct in practice; a
                // single va_arg cannot serve both types exactly.
                arg = va_arg(ap, const char*);
                // strlen(NULL) is UB; forbid it explicitly instead of crashing.
                if (arg == nullptr) {
                    return butil::Status(EINVAL, "%%s argument is NULL");
                }
                size = strlen(arg);
                if (size > 0) {
                    compbuf.append(arg, size);
                }
                format_arg_in_comp = true;
                ++nargs;
                break;
            case 'b':
                arg = va_arg(ap, const char*);
                size = va_arg(ap, size_t);
                // append(NULL, n>0) is UB; size==0 with NULL is a valid empty.
                if (arg == nullptr && size > 0) {
                    return butil::Status(EINVAL,
                                         "%%b argument is NULL with size=%lu",
                                         (unsigned long)size);
                }
                if (size > 0) {
                    compbuf.append(arg, size);
                }
                format_arg_in_comp = true;
                ++nargs;
                break;
            case '%':
                compbuf.push_back('%');
                break;
            default: {
                /* Try to detect printf format */
                static const char intfmts[] = "diouxX";
                static const char flags[] = "#0-+ ";
                char _format[24];
                char _printed[40];
                const char *_p = c+1;
                size_t _l = 0;
                va_list _cpy;

                /* Flags */
                while (*_p != '\0' && strchr(flags,*_p) != nullptr) _p++;

                /* Field width */
                while (*_p != '\0' && isdigit(*_p)) _p++;

                /* Precision */
                if (*_p == '.') {
                    _p++;
                    while (*_p != '\0' && isdigit(*_p)) _p++;
                }

                /* Copy va_list before consuming with va_arg */
                va_copy(_cpy, ap);

                /* Integer conversion (without modifiers) */
                if (strchr(intfmts,*_p) != nullptr) {
                    va_arg(ap,int);
                    goto fmt_valid;
                }

                /* Double conversion (without modifiers) */
                if (strchr("eEfFgGaA",*_p) != nullptr) {
                    va_arg(ap,double);
                    goto fmt_valid;
                }

                /* Size: char */
                if (_p[0] == 'h' && _p[1] == 'h') {
                    _p += 2;
                    if (*_p != '\0' && strchr(intfmts,*_p) != nullptr) {
                        va_arg(ap,int); /* char gets promoted to int */
                        goto fmt_valid;
                    }
                    goto fmt_invalid;
                }

                /* Size: short */
                if (_p[0] == 'h') {
                    _p += 1;
                    if (*_p != '\0' && strchr(intfmts,*_p) != nullptr) {
                        va_arg(ap,int); /* short gets promoted to int */
                        goto fmt_valid;
                    }
                    goto fmt_invalid;
                }

                /* Size: long long */
                if (_p[0] == 'l' && _p[1] == 'l') {
                    _p += 2;
                    if (*_p != '\0' && strchr(intfmts,*_p) != nullptr) {
                        va_arg(ap,long long);
                        goto fmt_valid;
                    }
                    goto fmt_invalid;
                }

                /* Size: long */
                if (_p[0] == 'l') {
                    _p += 1;
                    if (*_p != '\0' && strchr(intfmts,*_p) != nullptr) {
                        va_arg(ap,long);
                        goto fmt_valid;
                    }
                    goto fmt_invalid;
                }
                
            fmt_invalid:
                va_end(_cpy);
                return butil::Status(EINVAL, "Invalid format");

            fmt_valid:
                ++nargs;
                _l = _p + 1 - c;
                if (_l < sizeof(_format)-2) {
                    memcpy(_format, c, _l);
                    _format[_l] = '\0';
                    va_list _retry;
                    va_copy(_retry, _cpy);
                    const int plen = vsnprintf(_printed, sizeof(_printed), _format, _cpy);
                    if (plen < 0) {
                        va_end(_retry);
                        va_end(_cpy);
                        return butil::Status(EINVAL, "Failed to format redis command");
                    }
                    if (static_cast<size_t>(plen) >= sizeof(_printed)) {
                        std::vector<char> full(static_cast<size_t>(plen) + 1);
                        const int written = vsnprintf(full.data(), full.size(), _format, _retry);
                        if (written != plen) {
                            va_end(_retry);
                            va_end(_cpy);
                            return butil::Status(EINVAL, "Failed to format redis command");
                        }
                        compbuf.append(full.data(), plen);
                    } else if (plen > 0) {
                        compbuf.append(_printed, plen);
                    }
                    va_end(_retry);
                    /* Update current position (note: outer blocks
                     * increment c twice so compensate here) */
                    c = _p - 1;
                }
                va_end(_cpy);
                break;
            }  // end default
            }  // end switch
            
            ++c;
        }
    }
    if (quote_char) {
        const char* ctx_begin =
            quote_pos - std::min((size_t)(quote_pos - fmt), CTX_WIDTH);
        size_t ctx_size =
            std::min((size_t)(fmt + fmt_len - ctx_begin), CTX_WIDTH * 2 + 1);
        return butil::Status(EINVAL, "Unmatched quote: ...%.*s... (offset=%lu)",
                             (int)ctx_size, ctx_begin, quote_pos - fmt);
    }
    
    if (!compbuf.empty() || format_arg_in_comp) {
        if (FlushComponent(&nocount_buf, &compbuf, &ncomponent) != 0) {
            return AppendFailed();
        }
        format_arg_in_comp = false;
    }

    LOG_IF(ERROR, nargs == 0) << "You must call RedisCommandNoFormat() "
        "to replace RedisCommandFormatV without any args (to avoid potential "
        "formatting of conversion specifiers)";
    
    AppendHeader(*outbuf, '*', ncomponent);
    if (ncomponent != 0) {
        outbuf->append(nocount_buf.buf().movable());
    }
    return butil::Status::OK();
}

butil::Status RedisCommandFormat(butil::IOBuf* buf, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    const butil::Status st = RedisCommandFormatV(buf, fmt, ap);
    va_end(ap);
    return st;
}

butil::Status
RedisCommandNoFormat(butil::IOBuf* outbuf, const butil::StringPiece& cmd) {
    if (outbuf == nullptr || cmd == nullptr) {
        return butil::Status(EINVAL, "Param[outbuf] or [cmd] is NULL");
    }
    const size_t cmd_len = cmd.size();
    butil::IOBufAppender nocount_buf;
    std::string compbuf;  // A component
    compbuf.reserve(cmd_len + 16);
    int ncomponent = 0;
    char quote_char = 0;
    const char* quote_pos = cmd.data();
    for (const char* c = cmd.data(); c != cmd.data() + cmd.size(); ++c) {
        if (*c == ' ') {
            if (quote_char) {
                compbuf.push_back(*c);
            } else if (!compbuf.empty()) {
                if (FlushComponent(&nocount_buf, &compbuf, &ncomponent) != 0) {
                    return AppendFailed();
                }
            }
        } else if (*c == '"' || *c == '\'') {  // Check quotation.
            if (!quote_char) {  // begin quote
                quote_char = *c;
                quote_pos = c;
                if (!compbuf.empty()) {
                    if (FlushComponent(&nocount_buf, &compbuf, &ncomponent) != 0) {
                        return AppendFailed();
                    }
                }
            } else if (quote_char == *c) {
                const char last_char = (compbuf.empty() ? 0 : compbuf.back());
                if (last_char == '\\') {
                    // Even if the preceding chars are two consecutive backslashes
                    // (\\), still do the escaping, which is the behavior of
                    // official redis-cli.
                    compbuf.pop_back();
                    compbuf.push_back(*c);
                } else { // end quote
                    quote_char = 0;
                    if (FlushComponent(&nocount_buf, &compbuf, &ncomponent) != 0) {
                        return AppendFailed();
                    }
                }
            } else {
                compbuf.push_back(*c);
            }
        } else {
            compbuf.push_back(*c);
        }
    }
    if (quote_char) {
        const char* ctx_begin =
            quote_pos - std::min((size_t)(quote_pos - cmd.data()), CTX_WIDTH);
        size_t ctx_size =
            std::min((size_t)(cmd.data() + cmd.size() - ctx_begin), CTX_WIDTH * 2 + 1);
        return butil::Status(EINVAL, "Unmatched quote: ...%.*s... (offset=%lu)",
                             (int)ctx_size, ctx_begin, quote_pos - cmd.data());
    }
    
    if (!compbuf.empty()) {
        if (FlushComponent(&nocount_buf, &compbuf, &ncomponent) != 0) {
            return AppendFailed();
        }
    }

    AppendHeader(*outbuf, '*', ncomponent);
    if (ncomponent != 0) {
        outbuf->append(nocount_buf.buf().movable());
    }
    return butil::Status::OK();
}

butil::Status RedisCommandByComponents(butil::IOBuf* output,
                                      const butil::StringPiece* components,
                                      size_t ncomponents) {
    if (output == nullptr) {
        return butil::Status(EINVAL, "Param[output] is NULL");
    }
    AppendHeader(*output, '*', ncomponents);
    for (size_t i = 0; i < ncomponents; ++i) {
        AppendHeader(*output, '$', components[i].size());
        output->append(components[i].data(), components[i].size());
        output->append("\r\n", 2);
    }
    return butil::Status::OK();
}

RedisCommandParser::RedisCommandParser()
    : _parsing_array(false)
    , _length(0)
    , _index(0)
    , _used_bytes(0) {}

size_t RedisCommandParser::ParsedArgsSize() {
    return _args.size();
}

bool RedisCommandParser::MoveParsedArgsTo(butil::Arena* arena) {
    return CopyRedisArgs(&_args, arena);
}

bool CopyRedisArgs(std::vector<butil::StringPiece>* args, butil::Arena* arena) {
    std::vector<butil::StringPiece> copied;
    copied.reserve(args->size());
    for (const butil::StringPiece& arg : *args) {
        // Same layout as in RedisCommandParser: aligned and null-terminated.
        char* d = static_cast<char*>(arena->allocate((arg.size() / 8 + 1) * 8));
        if (d == nullptr) {
            return false;
        }
        if (!arg.empty()) {
            memcpy(d, arg.data(), arg.size());
        }
        d[arg.size()] = '\0';
        copied.emplace_back(d, arg.size());
    }
    args->swap(copied);
    return true;
}

ParseError RedisCommandParser::Consume(butil::IOBuf& buf,
                                       std::vector<butil::StringPiece>* args,
                                       butil::Arena* arena) {
    ParseError err = PARSE_OK;
    do {
        RedisCommandConsumeState state = ConsumeImpl(buf, arena, &err);
        if (state == CONSUME_STATE_CONTINUE) {
            continue;
        } else if (state == CONSUME_STATE_DONE) {
            break;
        } else {
            return err;
        }
    } while (true);
    
    args->swap(_args);
    Reset();
    return PARSE_OK;
}

RedisCommandConsumeState RedisCommandParser::ConsumeImpl(butil::IOBuf& buf,
                                                         butil::Arena* arena,
                                                         ParseError* err) {
    const auto pfc = static_cast<const char *>(buf.fetch1());
    if (pfc == nullptr) {
        *err = PARSE_ERROR_NOT_ENOUGH_DATA;
        return CONSUME_STATE_ERROR;
    }
    // '*' stands for array "*<size>\r\n<sub-reply1><sub-reply2>..."
    if (!_parsing_array && *pfc != '*') {
        if (!std::isalpha(static_cast<unsigned char>(*pfc))) {
            *err = PARSE_ERROR_TRY_OTHERS;
            return CONSUME_STATE_ERROR;
        }
        // The HTTP/2 connection preface ("PRI * HTTP/2.0\r\n...") is alpha-leading
        // and would otherwise be consumed as an inline redis command (first token
        // "PRI"), preventing protocol auto-detection from falling through to
        // HTTP/2 (e.g. gRPC clients). Defer to other protocols when the input
        // matches the preface, either fully or as a not-yet-complete prefix. No
        // valid redis command begins with these bytes, so this is unambiguous.
        // See issue #3109.
        static const char h2_preface[] = "PRI * HTTP/2.0\r\n";
        const size_t h2_preface_len = sizeof(h2_preface) - 1;
        if (*pfc == h2_preface[0]) {
            char head[h2_preface_len];
            const size_t n = buf.copy_to(head, h2_preface_len);
            if (memcmp(head, h2_preface, n) == 0) {
                *err = PARSE_ERROR_TRY_OTHERS;
                return CONSUME_STATE_ERROR;
            }
        }
        const size_t max_inline_size =
            FLAGS_redis_max_allocation_size > 0 ?
            static_cast<size_t>(FLAGS_redis_max_allocation_size) : 0;
        const size_t crlf_pos = FindCRLF(buf, max_inline_size + 2);
        if (crlf_pos == CRLF_NOT_FOUND) {
            if (buf.size() <= max_inline_size) {
                *err = PARSE_ERROR_NOT_ENOUGH_DATA;
                return CONSUME_STATE_ERROR;
            }
            if (buf.size() == max_inline_size + 1) {
                char last_char = '\0';
                buf.copy_to(&last_char, 1, max_inline_size);
                if (last_char == '\r') {
                    *err = PARSE_ERROR_NOT_ENOUGH_DATA;
                    return CONSUME_STATE_ERROR;
                }
            }
            LOG(ERROR) << "inline command exceeds max allocation size! max="
                       << FLAGS_redis_max_allocation_size << ", actually=" << buf.size();
            *err = PARSE_ERROR_ABSOLUTELY_WRONG;
            return CONSUME_STATE_ERROR;
        }
        if (crlf_pos > max_inline_size) {
            LOG(ERROR) << "inline command exceeds max allocation size! max="
                       << FLAGS_redis_max_allocation_size << ", actually=" << crlf_pos;
            *err = PARSE_ERROR_ABSOLUTELY_WRONG;
            return CONSUME_STATE_ERROR;
        }
        const size_t buf_size = crlf_pos;
        const auto copy_str = static_cast<char *>(arena->allocate(buf_size + 1));
        // arena->allocate() may return nullptr on allocation failure
        if (copy_str == nullptr) {
            LOG(FATAL) << "Arena failed allocation";
            *err = PARSE_ERROR_ABSOLUTELY_WRONG;
            return CONSUME_STATE_ERROR;
        }
        buf.copy_to(copy_str, buf_size);
        if (*copy_str == ' ') {
            *err = PARSE_ERROR_ABSOLUTELY_WRONG;
            return CONSUME_STATE_ERROR;
        }
        copy_str[buf_size] = '\0';
        size_t offset = 0;
        while (offset < crlf_pos && copy_str[offset] != ' ') {
            ++offset;
        }
        const auto first_arg = static_cast<char*>(arena->allocate(offset));
        memcpy(first_arg, copy_str, offset);
        for (size_t i = 0; i < offset; ++i) {
            first_arg[i] = tolower(static_cast<unsigned char>(first_arg[i]));
        }
        _args.push_back(butil::StringPiece(first_arg, offset));
        if (offset == crlf_pos) {
            // only one argument, directly return
            buf.pop_front(crlf_pos + 2);
            return CONSUME_STATE_DONE;
        }
        size_t arg_start_pos = ++offset;

        for (; offset < crlf_pos; ++offset) {
            if (copy_str[offset] != ' ') {
                continue;
            }
            const auto arg_length = offset - arg_start_pos;
            const auto arg = static_cast<char *>(arena->allocate(arg_length));
            memcpy(arg, copy_str + arg_start_pos, arg_length);
            _args.push_back(butil::StringPiece(arg, arg_length));
            arg_start_pos = ++offset;
        }

        if (arg_start_pos < crlf_pos) {
            // process the last argument
            const auto arg_length = crlf_pos - arg_start_pos;
            const auto arg = static_cast<char *>(arena->allocate(arg_length));
            memcpy(arg, copy_str + arg_start_pos, arg_length);
            _args.push_back(butil::StringPiece(arg, arg_length));
        }

        buf.pop_front(crlf_pos + 2);
        return CONSUME_STATE_DONE;
    }
    // '$' stands for bulk string "$<length>\r\n<string>\r\n"
    if (_parsing_array && *pfc != '$') {
        *err = PARSE_ERROR_ABSOLUTELY_WRONG;
        return CONSUME_STATE_ERROR;
    }
    char intbuf[32];  // enough for fc + 64-bit decimal + \r\n
    const size_t ncopied = buf.copy_to(intbuf, sizeof(intbuf) - 1);
    intbuf[ncopied] = '\0';
    const size_t crlf_pos = butil::StringPiece(intbuf, ncopied).find("\r\n");
    if (crlf_pos == butil::StringPiece::npos) {  // not enough data
        *err = PARSE_ERROR_NOT_ENOUGH_DATA;
        return CONSUME_STATE_ERROR;
    }
    char* endptr = nullptr;
    int64_t value = strtoll(intbuf + 1/*skip fc*/, &endptr, 10);
    if (endptr != intbuf + crlf_pos) {
        LOG(ERROR) << '`' << intbuf + 1 << "' is not a valid 64-bit decimal";
        *err = PARSE_ERROR_ABSOLUTELY_WRONG;
        return CONSUME_STATE_ERROR;
    }
    if (value < 0) {
        LOG(ERROR) << "Invalid len=" << value << " in redis command";
        *err = PARSE_ERROR_ABSOLUTELY_WRONG;
        return CONSUME_STATE_ERROR;
    }
    if (!_parsing_array) {
        if (value > (int64_t)(FLAGS_redis_max_allocation_size / sizeof(butil::StringPiece))) {
            LOG(ERROR) << "command array size exceeds limit! max="
                       << (FLAGS_redis_max_allocation_size / sizeof(butil::StringPiece))
                       << ", actually=" << value;
            *err = PARSE_ERROR_ABSOLUTELY_WRONG;
            return CONSUME_STATE_ERROR;
        }
        buf.pop_front(crlf_pos + 2/*CRLF*/);
        if (value == 0) {
            LOG(ERROR) << "Empty redis command array";
            *err = PARSE_ERROR_ABSOLUTELY_WRONG;
            return CONSUME_STATE_ERROR;
        }
        _parsing_array = true;
        _length = value;
        _index = 0;
        // NOTE: don't resize _args to `value' here. The count is just a
        // declaration and the arguments may never arrive; growing _args
        // lazily avoids committing up to -redis_max_allocation_size of a
        // connection from a ~12-byte incomplete command.
        return CONSUME_STATE_CONTINUE;
    }
    if (_index >= _length) {
        LOG(ERROR) << "Too many bulk strings in redis command";
        *err = PARSE_ERROR_ABSOLUTELY_WRONG;
        return CONSUME_STATE_ERROR;
    }
    const int64_t len = value;  // `value' is length of the string
    if (len < 0) {
        LOG(ERROR) << "string in command is nil!";
        *err = PARSE_ERROR_ABSOLUTELY_WRONG;
        return CONSUME_STATE_ERROR;
    }
    if (len > FLAGS_redis_max_allocation_size) {
        LOG(ERROR) << "command string exceeds max allocation size! max="
                   << FLAGS_redis_max_allocation_size << ", actually=" << len;
        *err = PARSE_ERROR_ABSOLUTELY_WRONG;
        return CONSUME_STATE_ERROR;
    }
    // Parsed arguments stay in the connection arena until the whole command
    // has arrived, so their sum, not only each argument, must be bounded by
    // -redis_max_allocation_size. Payload bytes are charged here; the _args
    // descriptors are bounded by the array-count check above.
    if (FLAGS_redis_max_allocation_size > 0 &&
        (uint64_t)_used_bytes + (uint64_t)len >
            (uint64_t)FLAGS_redis_max_allocation_size) {
        LOG(ERROR) << "accumulated command allocation exceeds max allocation "
                      "size! max=" << FLAGS_redis_max_allocation_size
                   << ", already=" << _used_bytes << ", requesting=" << len;
        *err = PARSE_ERROR_ABSOLUTELY_WRONG;
        return CONSUME_STATE_ERROR;
    }
    if (buf.size() < crlf_pos + 2 + (size_t)len + 2/*CRLF*/) {
        *err = PARSE_ERROR_NOT_ENOUGH_DATA;
        return CONSUME_STATE_ERROR;
    }
    buf.pop_front(crlf_pos + 2/*CRLF*/);
    char* d = (char*)arena->allocate((len/8 + 1) * 8);
    // Guard against allocation failure
    if (d == nullptr) {
        LOG(FATAL) << "Arena failed allocation";
        *err = PARSE_ERROR_ABSOLUTELY_WRONG;
        return CONSUME_STATE_ERROR;
    }
    buf.cutn(d, len);
    d[len] = '\0';
    _used_bytes += len;
    if (_args.size() <= (size_t)_index) {
        // Grow _args as the arguments arrive instead of upfront.
        _args.resize(_index + 1);
    }
    _args[_index].set(d, len);
    if (_index == 0) {
        // convert it to lowercase when it is command name
        for (int i = 0; i < len; ++i) {
            d[i] = ::tolower(static_cast<unsigned char>(d[i]));
        }
    }
    char crlf[2];
    buf.cutn(crlf, sizeof(crlf));
    if (crlf[0] != '\r' || crlf[1] != '\n') {
        LOG(ERROR) << "string in command is not ended with CRLF";
        *err = PARSE_ERROR_ABSOLUTELY_WRONG;
        return CONSUME_STATE_ERROR;
    }
    if (++_index == _length) {
        return CONSUME_STATE_DONE;
    }
    return CONSUME_STATE_CONTINUE;
}

void RedisCommandParser::Reset() {
    _parsing_array = false;
    _length = 0;
    _index = 0;
    _used_bytes = 0;
    _args.clear();
}

} // namespace brpc
