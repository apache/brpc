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

#include <string>                               // std::string
#include <iostream>
#include <gflags/gflags.h>
#include "butil/macros.h"
#include "butil/logging.h"                       // LOG
#include "butil/scoped_lock.h"
#include "butil/endpoint.h"
#include "butil/base64.h"
#include "butil/binary_printer.h"                // ToPrintable
#include "bthread/bthread.h"                    // bthread_usleep
#include "brpc/log.h"
#include "brpc/reloadable_flags.h"
#include "brpc/details/http_message.h"

namespace brpc {

DEFINE_bool(allow_chunked_length, false,
            "Allow both Transfer-Encoding and Content-Length headers are present.");
DEFINE_bool(http_allow_obs_fold, false,
            "Allow obsolete line folding (RFC 7230 3.2.4) of Content-Length "
            "and Transfer-Encoding, which front proxies may parse differently.");
DEFINE_bool(http_strict_header_token, false,
            "Reject a space inside any header field name (RFC 7230 3.2.6), "
            "not just inside the names that decide framing. Names carrying no "
            "framing semantics are accepted by default for compatibility.");
DEFINE_bool(http_allow_multiple_host_headers, false,
            "Accept an http request carrying more than one Host header field "
            "line, which RFC 9112 3.2 requires to be answered with 400. The "
            "lines are folded into a single `host: a.com,b.com' value, so the "
            "authority resolved from it matches neither of them.");
DEFINE_bool(allow_http_1_1_request_without_host, true,
            "Allow HTTP/1.1 request without host which violates the HTTP/1.1 specification.");
DEFINE_bool(http_verbose, false,
            "[DEBUG] Print EVERY http request/response");
DEFINE_int32(http_verbose_max_body_length, 512,
             "[DEBUG] Max body length printed when -http_verbose is on");
DEFINE_bool(http_check_outbound_header_crlf, true,
            "Skip outbound http header fields whose name or value contains "
            "CR/LF to prevent request/response splitting.");
DEFINE_uint32(http_max_header_count, 100,
              "Reject a message carrying more than so many header fields. "
              "0 lifts the limit.");
DECLARE_int64(socket_max_unwritten_bytes);
DECLARE_uint64(max_body_size);

// Implement callbacks for http parser

int HttpMessage::on_message_begin(http_parser *parser) {
    HttpMessage *http_message = (HttpMessage *)parser->data;
    http_message->_stage = HTTP_ON_MESSAGE_BEGIN;
    return 0;
}

// For request
int HttpMessage::on_url(http_parser *parser, 
                        const char *at, const size_t length) {
    HttpMessage *http_message = (HttpMessage *)parser->data;
    http_message->_stage = HTTP_ON_URL;
    http_message->_url.append(at, length);
    return 0;
}

// For response
int HttpMessage::on_status(http_parser *parser, const char *, const size_t) {
    HttpMessage *http_message = (HttpMessage *)parser->data;
    http_message->_stage = HTTP_ON_STATUS;
    // According to https://www.w3.org/Protocols/rfc2616/rfc2616-sec6.html
    // Client is not required to examine or display the Reason-Phrase
    return 0;
}

// http://www.w3.org/Protocols/rfc2616/rfc2616-sec4.html#sec4.2
// Multiple message-header fields with the same field-name MAY be present in a
// message if and only if the entire field-value for that header field is
// defined as a comma-separated list [i.e., #(values)]. It MUST be possible to
// combine the multiple header fields into one "field-name: field-value" pair,
// without changing the semantics of the message, by appending each subsequent
// field-value to the first, each separated by a comma. The order in which
// header fields with the same field-name are received is therefore significant
// to the interpretation of the combined field value, and thus a proxy MUST NOT
// change the order of these field values when a message is forwarded. 
int HttpMessage::on_header_field(http_parser *parser,
                                 const char *at, const size_t length) {
    if (parser->flags & F_TRAILING) {
        // Drop chunked trailers instead of merging them into the header map.
        // A front-end that strips or rewrites headers (Authorization,
        // X-Forwarded-For, ...) only looks at the header section, so anything
        // accepted here would be a header smuggled past it. HTTP/1 trailers
        // have no reader API in bRPC anyway. Supporting them later should add
        // a separate map rather than reuse this one.
        return 0;
    }
    HttpMessage *http_message = (HttpMessage *)parser->data;
    if (http_message->_stage != HTTP_ON_HEADER_FIELD) {
        http_message->_stage = HTTP_ON_HEADER_FIELD;
        http_message->_cur_header.clear();
    }
    http_message->_cur_header.append(at, length);
    return 0;
}

int HttpMessage::on_header_value(http_parser *parser,
                                 const char *at, const size_t length) {
    if (parser->flags & F_TRAILING) {
        // See the comment in on_header_field().
        return 0;
    }
    HttpMessage *http_message = (HttpMessage *)parser->data;
    bool first_entry = false;
    if (http_message->_stage != HTTP_ON_HEADER_VALUE) {
        http_message->_stage = HTTP_ON_HEADER_VALUE;
        first_entry = true;
        if (http_message->_cur_header.empty()) {
            LOG(ERROR) << "Header name is empty";
            return -1;
        }
        HttpHeader& header = http_message->header();
        // RFC 9112 section 3.2: a server MUST respond with 400 to a request
        // message that contains more than one Host header field line. Host is
        // not a comma-separated list, so the folding below merges a second
        // line into `host: a.com,b.com' and ParseHttpMessage() then resolves
        // an authority that matches neither value, while a front proxy that
        // read only one of the lines routed the request as that one.
        if (!FLAGS_http_allow_multiple_host_headers &&
            parser->type == HTTP_REQUEST &&
            http_message->_cur_header.size() == 4 &&
            butil::CaseIgnoredEqual()(http_message->_cur_header, "host") &&
            header.GetHeader(http_message->_cur_header) != nullptr) {
            LOG(ERROR) << "Duplicated Host header";
            return -1;
        }
        if (header.CanFoldedInLine(http_message->_cur_header)) {
            http_message->_cur_value =
                &header.GetOrAddHeader(http_message->_cur_header);
        } else {
            http_message->_cur_value =
                &header.AddHeader(http_message->_cur_header);
        }

        if (FLAGS_http_max_header_count > 0 &&
            header.HeaderCount() > FLAGS_http_max_header_count) {
            LOG(ERROR) << "Too many headers, max="
                       << FLAGS_http_max_header_count;
            return -1;
        }

        if (http_message->_cur_value && !http_message->_cur_value->empty()) {
            http_message->_cur_value->append(
                header.HeaderValueDelimiter(http_message->_cur_header));
        }
    }
    if (http_message->_cur_value) {
        http_message->_cur_value->append(at, length);
    }
    if (FLAGS_http_verbose) {
        butil::IOBufBuilder* vs = http_message->_vmsgbuilder.get();
        if (vs == nullptr) {
            vs = new butil::IOBufBuilder;
            http_message->_vmsgbuilder.reset(vs);
            if (parser->type == HTTP_REQUEST) {
                *vs << "[ HTTP REQUEST @" << butil::my_ip() << " ]\n< "
                    << HttpMethod2Str((HttpMethod)parser->method) << ' '
                    << http_message->_url << " HTTP/" << parser->http_major
                    << '.' << parser->http_minor;
            } else {
                // NOTE: http_message->header().status_code() may not be set yet.
                *vs << "[ HTTP RESPONSE @" << butil::my_ip() << " ]\n< HTTP/"
                    << parser->http_major
                    << '.' << parser->http_minor << ' ' << parser->status_code
                    << ' ' << HttpReasonPhrase(parser->status_code);
            }
        }
        if (first_entry) {
            *vs << "\n< " << http_message->_cur_header << ": ";
        }
        vs->write(at, length);
    }
    return 0;
}

int HttpMessage::on_headers_complete(http_parser *parser) {
    HttpMessage* http_message = (HttpMessage *)parser->data;
    http_message->_stage = HTTP_ON_HEADERS_COMPLETE;
    if (parser->http_major > 1) {
        // NOTE: this checking is a MUST because ProcessHttpResponse relies
        // on it to cast InputMessageBase* into different types.
        LOG(WARNING) << "Invalid major_version=" << parser->http_major;
        parser->http_major = 1;
    }
    HttpHeader& headers = http_message->header();
    if (headers.HasSetCookieHeaders()) {
        headers.SyncSetCookieHeaders();
    }
    headers.set_version(parser->http_major, parser->http_minor);
    // Only for response
    // http_parser may set status_code to 0 when the field is not needed,
    // e.g. in a request. In principle status_code is undefined in a request,
    // but to be consistent and not surprise users, we set it to OK as well.
    headers.set_status_code(
        !parser->status_code ? HTTP_STATUS_OK : parser->status_code);
    // Only for request
    // method is 0(which is DELETE) for response as well. Since users are
    // unlikely to check method of a response, we don't do anything.
    headers.set_method(static_cast<HttpMethod>(parser->method));
    bool is_http_request = parser->type == HTTP_REQUEST;
    // bRPC does not tunnel CONNECT, so the parser completes the message at
    // the end of its headers (see s_headers_done in http_parser.cpp) and any
    // body bytes would be parsed as the next request on the connection.
    // RFC 9110 section 9.3.6 gives CONNECT no content semantics, so reject
    // requests that declare a body instead of forwarding those bytes.
    if (is_http_request && parser->method == HTTP_CONNECT &&
        (parser->uses_transfer_encoding || (parser->flags & F_CONTENTLENGTH))) {
        LOG(ERROR) << "HTTP protocol error: CONNECT request with body";
        return -1;
    }
    if (is_http_request && headers.uri().SetHttpURL(http_message->_url) != 0) {
        LOG(ERROR) << "Fail to parse url=`" << http_message->_url << '\'';
        return -1;
    }
    // https://datatracker.ietf.org/doc/html/rfc2616#section-5.2
    //1. If Request-URI is an absoluteURI, the host is part of the Request-URI.
    //Any Host header field value in the request MUST be ignored.
    //2. If the Request-URI is not an absoluteURI, and the request includes a
    //Host header field, the host is determined by the Host header field value.
    //3. If the host as determined by rule 1 or 2 is not a valid host on the
    //server, the responce MUST be a 400 (Bad Request) error messsage.
    URI& uri = headers.uri();
    if (uri._host.empty()) {
        const std::string* host_header = headers.GetHeader("host");
        if (host_header != nullptr) {
            uri.SetHostAndPort(*host_header);
        }
    }

    // https://datatracker.ietf.org/doc/html/rfc2616#section-14.23
    // All Internet-based HTTP/1.1 servers MUST respond with a 400 (Bad Request)
    // status code to any HTTP/1.1 request message which lacks a Host header field.
    if (uri.host().empty() && is_http_request &&
        !headers.before_http_1_1() &&
        !FLAGS_allow_http_1_1_request_without_host) {
        LOG(ERROR) << "HTTP protocol error: missing host header";
        return -1;
    }

    // https://datatracker.ietf.org/doc/html/rfc7230#section-3.3.3
    // If a message is received with both a Transfer-Encoding and a
    // Content-Length header field, the Transfer-Encoding overrides the
    // Content-Length. Such a message might indicate an attempt to
    // perform request smuggling (Section 9.5) or response splitting
    // (Section 9.4) and ought to be handled as an error. A sender MUST
    // remove the received Content-Length field prior to forwarding such
    // a message.

    // Reject message if both Transfer-Encoding and Content-Length headers
    // are present or if allowed by gflag and 'Transfer-Encoding'
    // is chunked - remove Content-Length and serve request.
    if (parser->uses_transfer_encoding && parser->flags & F_CONTENTLENGTH) {
        if (parser->flags & F_CHUNKED && FLAGS_allow_chunked_length) {
            headers.RemoveHeader("Content-Length");
        } else {
            LOG(ERROR) << "HTTP protocol error: both Content-Length "
                       << "and Transfer-Encoding are set.";
            return -1;
        }
    }

    // https://www.rfc-editor.org/rfc/rfc9112#section-6.3
    // A server MUST NOT send Transfer-Encoding or Content-Length in any 1xx
    // (Informational) response. Otherwise http_parser reads a body for the
    // interim response, consuming the following final response as body or
    // leaving it on a pooled connection for the next RPC.
    if (parser->type == HTTP_RESPONSE &&
        parser->status_code >= 100 && parser->status_code < 200 &&
        (parser->uses_transfer_encoding || (parser->flags & F_CONTENTLENGTH))) {
        LOG(ERROR) << "HTTP protocol error: 1xx response with body framing";
        return -1;
    }

    // If server receives a response to a HEAD request, returns 1 and then
    // the parser will interpret that as saying that this message has no body.
    if (parser->type == HTTP_RESPONSE &&
        http_message->request_method() == HTTP_METHOD_HEAD) {
        return 1;
    }
    return 0;
}

int HttpMessage::UnlockAndFlushToBodyReader(std::unique_lock<butil::Mutex>& mu) {
    if (_body.empty()) {
        mu.unlock();
        return 0;
    }
    butil::IOBuf body_seen = _body.movable();
    ProgressiveReader* r = _body_reader;
    mu.unlock();
    for (size_t i = 0; i < body_seen.backing_block_num(); ++i) {
        butil::StringPiece blk = body_seen.backing_block(i);
        butil::Status st = r->OnReadOnePart(blk.data(), blk.size());
        if (!st.ok()) {
            mu.lock();
            _body_reader = nullptr;
            mu.unlock();
            r->OnEndOfMessage(st);
            return -1;
        }
    }
    return 0;
}

int HttpMessage::on_body_cb(http_parser *parser,
                            const char *at, const size_t length) {
    return static_cast<HttpMessage*>(parser->data)->OnBody(at, length);
}

int HttpMessage::on_message_complete_cb(http_parser *parser) {
    const int rc = static_cast<HttpMessage*>(parser->data)->OnMessageComplete();
    if (rc == 0) {
        // Stop at the end of this message. Otherwise http_parser goes on with
        // the next pipelined message in the same buffer and its url, headers
        // and body are appended to this HttpMessage, merging the two.
        // ParseFromArray() and ParseFromIOBuf() return the bytes consumed up
        // to here, and the caller parses the rest into a new HttpMessage.
        http_parser_pause(parser, 1);
    }
    return rc;
}

int HttpMessage::OnBody(const char *at, const size_t length) {
    if (!_read_body_progressively) {
        if (length > FLAGS_max_body_size ||
            _body_size > FLAGS_max_body_size - length) {
            _body_too_large = true;
            return -1;
        }
        _body_size += length;
    }
    if (_vmsgbuilder) {
        if (_stage != HTTP_ON_BODY) {
            // only add prefix at first entry.
            *_vmsgbuilder << "\n<\n";
        }
        if (_read_body_progressively &&
            // If the status_code is non-OK, the body is likely to be the error
            // description which is very helpful for debugging. Otherwise
            // the body is probably streaming data which is too long to print.
            header().status_code() == HTTP_STATUS_OK) {
            LOG(INFO) << '\n' << _vmsgbuilder->buf();
            _vmsgbuilder.reset(nullptr);
        } else {
            if (_vbodylen < (size_t)FLAGS_http_verbose_max_body_length) {
                int plen = std::min(length, (size_t)FLAGS_http_verbose_max_body_length
                                    - _vbodylen);
                std::string str = butil::ToPrintableString(
                    at, plen, std::numeric_limits<size_t>::max());
                _vmsgbuilder->write(str.data(), str.size());
            }
            _vbodylen += length;
        }
    }
    if (_stage != HTTP_ON_BODY) {
        _stage = HTTP_ON_BODY;
    }
    if (!_read_body_progressively) {
        // Normal read.
        if (nullptr != _current_source_iobuf) {
            _current_source_iobuf->append_to(
                &_body, length, _parsed_block_size + (at - _current_block_base));
        } else {
            _body.append(at, length);
        }
        return 0;
    }
    // Progressive read.
    std::unique_lock<butil::Mutex> mu(_body_mutex);
    ProgressiveReader* r = _body_reader;
    while (r == nullptr) {
        // When _body is full, the sleep-waiting may block parse handler
        // of the protocol. A more efficient solution is to remove the
        // socket from epoll and add it back when the _body is not full,
        // which requires a set of complicated "pause" and "unpause"
        // asynchronous API. We just leave the job to bthread right now
        // to make everything work.
        if ((int64_t)_body.size() <= FLAGS_socket_max_unwritten_bytes) {
            _body.append(at, length);
            return 0;
        }
        mu.unlock();
        bthread_usleep(10000/*10ms*/);
        mu.lock();
        r = _body_reader;
    }
    // Safe to operate _body_reader outside lock because OnBody() is
    // guaranteed to be called by only one thread.
    if (UnlockAndFlushToBodyReader(mu) != 0) {
        return -1;
    }
    butil::Status st = r->OnReadOnePart(at, length);
    if (st.ok()) {
        return 0;
    }
    mu.lock();
    _body_reader = nullptr;
    mu.unlock();
    r->OnEndOfMessage(st);
    return -1;
}

int HttpMessage::OnMessageComplete() {
    if (_vmsgbuilder) {
        if (_vbodylen > (size_t)FLAGS_http_verbose_max_body_length) {
            *_vmsgbuilder << "\n<skipped " << _vbodylen
                - (size_t)FLAGS_http_verbose_max_body_length << " bytes>";
        }
        LOG(INFO) << '\n' << _vmsgbuilder->buf();
        _vmsgbuilder.reset(nullptr);
    }
    _cur_header.clear();
    _cur_value = nullptr;
    if (!_read_body_progressively) {
        // Normal read.
        _stage = HTTP_ON_MESSAGE_COMPLETE;
        return 0;
    }
    // Progressive read.
    std::unique_lock<butil::Mutex> mu(_body_mutex);
    _stage = HTTP_ON_MESSAGE_COMPLETE;
    if (_body_reader != nullptr) {
        // Solve the case: SetBodyReader quit at ntry=MAX_TRY with non-empty
        // _body and the remaining _body is just the last part.
        // Make sure _body is emptied.
        if (UnlockAndFlushToBodyReader(mu) != 0) {
            return -1;
        }
        mu.lock();
        ProgressiveReader* r = _body_reader;
        _body_reader = nullptr;
        mu.unlock();
        r->OnEndOfMessage(butil::Status());
    }
    return 0;
}

class FailAllRead : public ProgressiveReader {
public:
    // @ProgressiveReader
    butil::Status OnReadOnePart(const void* /*data*/, size_t /*length*/) {
        return butil::Status(-1, "Trigger by FailAllRead at %s:%d",
                            __FILE__, __LINE__);
    }
    void OnEndOfMessage(const butil::Status&) {}
};

static FailAllRead* s_fail_all_read = nullptr;
static pthread_once_t s_fail_all_read_once = PTHREAD_ONCE_INIT;
static void CreateFailAllRead() { s_fail_all_read = new FailAllRead; }

void HttpMessage::SetBodyReader(ProgressiveReader* r) {
    if (!_read_body_progressively) {
        return r->OnEndOfMessage(
            butil::Status(EPERM, "Call SetBodyReader on HttpMessage with"
                         " read_body_progressively=false"));
    }
    const int MAX_TRY = 3;
    int ntry = 0;
    do {
        std::unique_lock<butil::Mutex> mu(_body_mutex);
        if (_body_reader != nullptr) {
            mu.unlock();
            return r->OnEndOfMessage(
                butil::Status(EPERM, "SetBodyReader is called more than once"));
        }
        if (_body.empty()) {
            if (_stage <= HTTP_ON_BODY) {
                _body_reader = r;
                return;
            } else {  // The body is complete and successfully consumed.
                mu.unlock();
                return r->OnEndOfMessage(butil::Status());
            }
        } else if (_stage <= HTTP_ON_BODY && ++ntry >= MAX_TRY) {
            // Stop making _body empty after we've tried several times.
            // If _stage is greater than HTTP_ON_BODY, neither OnBody() nor
            // OnMessageComplete() will be called in future, we have to spin
            // another time to empty _body.
            _body_reader = r;
            return;
        }
        butil::IOBuf body_seen = _body.movable();
        mu.unlock();
        for (size_t i = 0; i < body_seen.backing_block_num(); ++i) {
            butil::StringPiece blk = body_seen.backing_block(i);
            butil::Status st = r->OnReadOnePart(blk.data(), blk.size());
            if (!st.ok()) {
                pthread_once(&s_fail_all_read_once, CreateFailAllRead);
                mu.lock();
                if (_stage <= HTTP_ON_BODY) {
                    // Fail the next OnBody() to close the socket.
                    _body_reader = s_fail_all_read;
                }
                // Discard any data buffered while OnReadOnePart ran.
                _body.clear();
                mu.unlock();
                r->OnEndOfMessage(st);
                return;
            }
        }
    } while (true);
}

const http_parser_settings g_parser_settings = {
    &HttpMessage::on_message_begin,
    &HttpMessage::on_url,
    &HttpMessage::on_status,
    &HttpMessage::on_header_field,
    &HttpMessage::on_header_value,
    &HttpMessage::on_headers_complete,
    &HttpMessage::on_body_cb,
    &HttpMessage::on_message_complete_cb
};

HttpMessage::HttpMessage(bool read_body_progressively,
                         HttpMethod request_method)
    : _request_method(request_method)
    , _read_body_progressively(read_body_progressively) {
    http_parser_init(&_parser, HTTP_BOTH);
    _parser.allow_chunked_length = 1;
    _parser.allow_obs_fold = FLAGS_http_allow_obs_fold;
    _parser.strict_header_token = FLAGS_http_strict_header_token;
    _parser.data = this;
}

HttpMessage::~HttpMessage() {
    if (_body_reader) {
        ProgressiveReader* saved_body_reader = _body_reader;
        _body_reader = nullptr;
        // Successfully ended message is ended in OnMessageComplete() or
        // SetBodyReader() and _body_reader should be null-ed. Non-null
        // _body_reader here just means the socket is broken before completion
        // of the message.
        saved_body_reader->OnEndOfMessage(
            butil::Status(ECONNRESET, "The socket was broken"));
    }
}

// The parser is paused at the end of each message, which is not an error.
static bool ParserOk(const http_parser& parser) {
    return HTTP_PARSER_ERRNO(&parser) == HPE_OK ||
        HTTP_PARSER_ERRNO(&parser) == HPE_PAUSED;
}

ssize_t HttpMessage::ParseFromArray(const char *data, const size_t length) {
    if (Completed()) {
        if (length == 0) {
            return 0;
        }
        LOG(ERROR) << "Append data(len=" << length
                   << ") to already-completed message";
        return -1;
    }
    const size_t nprocessed =
        http_parser_execute(&_parser, &g_parser_settings, data, length);
    if (!ParserOk(_parser)) {
        // May try HTTP on other formats, failure is norm.
        RPC_VLOG << "Fail to parse http message, parser=" << _parser
                 << ", buf=`" << butil::StringPiece(data, length) << '\'';
        return -1;
    } 
    _parsed_length += nprocessed;
    return nprocessed;
}

ssize_t HttpMessage::ParseFromIOBuf(const butil::IOBuf &buf) {
    if (Completed()) {
        if (buf.empty()) {
            return 0;
        }
        LOG(ERROR) << "Append data(len=" << buf.size()
                   << ") to already-completed message";
        return -1;
    }
    _parsed_block_size = 0;
    _current_source_iobuf = &buf;
    BRPC_SCOPE_EXIT {
        _current_source_iobuf = nullptr;
    };
    size_t nprocessed = 0;
    for (size_t i = 0; i < buf.backing_block_num(); ++i) {
        butil::StringPiece blk = buf.backing_block(i);
        if (blk.empty()) {
            // length=0 will be treated as EOF by http_parser, must skip.
            continue;
        }
        _current_block_base = blk.data();
        size_t n = http_parser_execute(
            &_parser, &g_parser_settings, blk.data(), blk.size());
        nprocessed += n;
        _parsed_block_size += n;
        if (!ParserOk(_parser)) {
            // May try HTTP on other formats, failure is norm.
            RPC_VLOG << "Fail to parse http message, parser=" << _parser
                     << ", buf=" << butil::ToPrintable(buf);
            return -1;
        }
        if (Completed()) {
            break;
        }
    }
    _parsed_length += nprocessed;
    return (ssize_t)nprocessed;
}

static void DescribeHttpParserFlags(std::ostream& os, unsigned int flags) {
    if (flags & F_CHUNKED) {
        os << "F_CHUNKED|";
    }
    if (flags & F_CONNECTION_KEEP_ALIVE) {
        os << "F_CONNECTION_KEEP_ALIVE|";
    }
    if (flags & F_CONNECTION_CLOSE) {
        os << "F_CONNECTION_CLOSE|";
    }
    if (flags & F_TRAILING) {
        os << "F_TRAILING|";
    }
    if (flags & F_UPGRADE) {
        os << "F_UPGRADE|";
    }
    if (flags & F_SKIPBODY) {
        os << "F_SKIPBODY|";
    }
    if (flags & F_CONTENTLENGTH) {
        os << "F_CONTENTLENGTH|";
    }
}

std::ostream& operator<<(std::ostream& os, const http_parser& parser) {
    os << "{type=" << http_parser_type_name((http_parser_type)parser.type)
       << " flags=`";
    DescribeHttpParserFlags(os, parser.flags);
    os << "' state=" << http_parser_state_name(parser.state)
       << " header_state=" << http_parser_header_state_name(
           parser.header_state)
       << " http_errno=`" << http_errno_description(
           (http_errno)parser.http_errno)
       << "' index=" << parser.index
       << " nread=" << parser.nread
       << " content_length=" << parser.content_length
       << " http_major=" << parser.http_major
       << " http_minor=" << parser.http_minor;
    if (parser.type == HTTP_RESPONSE || parser.type == HTTP_BOTH) {
        os << " status_code=" << parser.status_code;
    }
    if (parser.type == HTTP_REQUEST || parser.type == HTTP_BOTH) {
        os << " method=" << HttpMethod2Str((HttpMethod)parser.method);
    }
    os << " data=" << parser.data
       << '}';
    return os;
}

#define BRPC_CRLF "\r\n"

// A header field-name or field-value carrying a raw CR or LF lets whoever
// controls it close the current line and inject extra header fields (or a
// body) into the serialized message, i.e. HTTP request/response splitting.
// The inbound parser already refuses these bytes; the outbound path drops
// such fields so a value forwarded from an untrusted source can't smuggle
// headers. Gated by -http_check_outbound_header_crlf so it can be turned
// off on hot paths that never forward untrusted header values.
static bool HeaderHasCRLF(const std::string& s) {
    return FLAGS_http_check_outbound_header_crlf &&
        s.find_first_of("\r\n") != std::string::npos;
}

// Request format
// Request       = Request-Line              ; Section 5.1
//                 *(( general-header        ; Section 4.5
//                  | request-header         ; Section 5.3
//                  | entity-header ) CRLF)  ; Section 7.1
//                  CRLF
//                 [ message-body ]          ; Section 4.3
// Request-Line   = Method SP Request-URI SP HTTP-Version CRLF
// Method         = "OPTIONS"                ; Section 9.2
//                | "GET"                    ; Section 9.3
//                | "HEAD"                   ; Section 9.4
//                | "POST"                   ; Section 9.5
//                | "PUT"                    ; Section 9.6
//                | "DELETE"                 ; Section 9.7
//                | "TRACE"                  ; Section 9.8
//                | "CONNECT"                ; Section 9.9
//                | extension-method
// extension-method = token
void MakeRawHttpRequest(butil::IOBuf* request,
                        HttpHeader* h,
                        const butil::EndPoint& remote_side,
                        const butil::IOBuf* content) {
    butil::IOBufBuilder os;
    os << HttpMethod2Str(h->method()) << ' ';
    const URI& uri = h->uri();
    uri.PrintWithoutHost(os); // host is sent by "Host" header.
    os << " HTTP/" << h->major_version() << '.'
       << h->minor_version() << BRPC_CRLF;
    // Never use "Content-Length" set by user.
    h->RemoveHeader("Content-Length");
    const std::string* transfer_encoding = h->GetHeader("Transfer-Encoding");
    // CONNECT has no content semantics (RFC 9110 9.3.6) and GET bodies are
    // not supported, so omit body framing and content for both.
    const bool is_contentless = h->method() == HTTP_METHOD_GET ||
                                h->method() == HTTP_METHOD_CONNECT;
    if (is_contentless) {
        h->RemoveHeader("Transfer-Encoding");
    } else if (!transfer_encoding) {
        // https://datatracker.ietf.org/doc/html/rfc7230#section-3.3.2
        // A sender MUST NOT send a Content-Length header field in any message
        // that contains a Transfer-Encoding header field.
        os << "Content-Length: " << (content ? content->length() : 0)
           << BRPC_CRLF;
    }
    // `Expect: 100-continue' is not supported, remove it.
    const std::string* expect = h->GetHeader("Expect");
    if (expect && *expect == "100-continue") {
        h->RemoveHeader("Expect");
    }
    //rfc 7230#section-5.4:
    //A client MUST send a Host header field in all HTTP/1.1 request
    //messages. If the authority component is missing or undefined for
    //the target URI, then a client MUST send a Host header field with an
    //empty field-value.
    //rfc 7231#sec4.3:
    //the request-target consists of only the host name and port number of 
    //the tunnel destination, separated by a colon. For example,
    //Host: server.example.com:80
    if (h->GetHeader("host") == nullptr) {
        os << "Host: ";
        if (!uri.host().empty()) {
            os << uri.host();
            if (uri.port() >= 0) {
                os << ':' << uri.port();
            }
        } else if (remote_side.port != 0) {
            os << remote_side;
        }
        os << BRPC_CRLF;
    }
    if (!h->content_type().empty()) {
        if (HeaderHasCRLF(h->content_type())) {
            LOG(WARNING) << "Skip Content-Type `"
                         << butil::ToPrintable(h->content_type())
                         << "' containing CR/LF to avoid injection";
        } else {
            os << "Content-Type: " << h->content_type()
               << BRPC_CRLF;
        }
    }
    for (HttpHeader::HeaderIterator it = h->HeaderBegin();
         it != h->HeaderEnd(); ++it) {
        if (HeaderHasCRLF(it->first) || HeaderHasCRLF(it->second)) {
            LOG(WARNING) << "Skip header `" << butil::ToPrintable(it->first)
                         << ": " << butil::ToPrintable(it->second)
                         << "' containing CR/LF to avoid injection";
            continue;
        }
        os << it->first << ": " << it->second << BRPC_CRLF;
    }
    if (h->GetHeader("Accept") == nullptr) {
        os << "Accept: */*" BRPC_CRLF;
    }
    // The fake "curl" user-agent may let servers return plain-text results.
    if (h->GetHeader("User-Agent") == nullptr) {
        os << "User-Agent: brpc/1.0 curl/7.0" BRPC_CRLF;
    }
    const std::string& user_info = h->uri().user_info();
    if (!user_info.empty() && h->GetHeader("Authorization") == nullptr) {
        // NOTE: just assume user_info is well formatted, namely
        // "<user_name>:<password>". Users are very unlikely to add extra
        // characters in this part and even if users did, most of them are
        // invalid and rejected by http_parser_parse_url().
        std::string encoded_user_info;
        butil::Base64Encode(user_info, &encoded_user_info);
        os << "Authorization: Basic " << encoded_user_info << BRPC_CRLF;
    }
    os << BRPC_CRLF;  // CRLF before content
    os.move_to(*request);
    if (!is_contentless && content) {
        request->append(*content);
    }
}

// Response format
// Response     = Status-Line               ; Section 6.1
//                *(( general-header        ; Section 4.5
//                 | response-header        ; Section 6.2
//                 | entity-header ) CRLF)  ; Section 7.1
//                CRLF
//                [ message-body ]          ; Section 7.2
// Status-Line = HTTP-Version SP Status-Code SP Reason-Phrase CRLF
void MakeRawHttpResponse(butil::IOBuf* response,
                         HttpHeader* h,
                         butil::IOBuf* content) {
    butil::IOBufBuilder os;
    os << "HTTP/" << h->major_version() << '.'
       << h->minor_version() << ' ' << h->status_code()
       << ' ' << h->reason_phrase() << BRPC_CRLF;
    bool is_invalid_content = h->status_code() < HTTP_STATUS_OK ||
                              h->status_code() == HTTP_STATUS_NO_CONTENT;
    bool is_head_req = h->method() == HTTP_METHOD_HEAD;
    if (is_invalid_content) {
        // https://www.rfc-editor.org/rfc/rfc7230#section-3.3.1
        // A server MUST NOT send a Transfer-Encoding header field in any
        // response with a status code of 1xx (Informational) or 204 (No
        // Content).
        h->RemoveHeader("Transfer-Encoding");
        // https://www.rfc-editor.org/rfc/rfc7230#section-3.3.2
        // A server MUST NOT send a Content-Length header field in any response
        // with a status code of 1xx (Informational) or 204 (No Content).
        h->RemoveHeader("Content-Length");
    } else {
        const std::string* transfer_encoding = h->GetHeader("Transfer-Encoding");
        // https://datatracker.ietf.org/doc/html/rfc7230#section-3.3.2
        // A sender MUST NOT send a Content-Length header field in any message
        // that contains a Transfer-Encoding header field.
        if (transfer_encoding) {
            h->RemoveHeader("Content-Length");
        }
        if (content) {
            const std::string* content_length = h->GetHeader("Content-Length");
            if (is_head_req) {
                if (!content_length && !transfer_encoding) {
                    // Prioritize "Content-Length" set by user.
                    // If "Content-Length" is not set, set it to the length of content.
                    os << "Content-Length: " << content->length() << BRPC_CRLF;
                }
            } else {
                if (!transfer_encoding) {
                    if (content_length) {
                        h->RemoveHeader("Content-Length");
                    }
                    // Never use "Content-Length" set by user.
                    // Always set Content-Length since lighttpd requires the header to be
                    // set to 0 for empty content.
                    os << "Content-Length: " << content->length() << BRPC_CRLF;
                }
            }
        }
    }
    if (!is_invalid_content && !h->content_type().empty()) {
        if (HeaderHasCRLF(h->content_type())) {
            LOG(WARNING) << "Skip Content-Type `"
                         << butil::ToPrintable(h->content_type())
                         << "' containing CR/LF to avoid injection";
        } else {
            os << "Content-Type: " << h->content_type()
               << BRPC_CRLF;
        }
    }
    for (HttpHeader::HeaderIterator it = h->HeaderBegin();
         it != h->HeaderEnd(); ++it) {
        if (HeaderHasCRLF(it->first) || HeaderHasCRLF(it->second)) {
            LOG(WARNING) << "Skip header `" << butil::ToPrintable(it->first)
                         << ": " << butil::ToPrintable(it->second)
                         << "' containing CR/LF to avoid injection";
            continue;
        }
        os << it->first << ": " << it->second << BRPC_CRLF;
    }
    os << BRPC_CRLF;  // CRLF before content
    os.move_to(*response);

    // https://datatracker.ietf.org/doc/html/rfc7231#section-4.3.2
    // The HEAD method is identical to GET except that the server MUST NOT
    // send a message body in the response (i.e., the response terminates at
    // the end of the header section).
    if (!is_invalid_content && !is_head_req && content) {
        response->append(butil::IOBuf::Movable(*content));
    }
}
#undef BRPC_CRLF

} // namespace brpc
