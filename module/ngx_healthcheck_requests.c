#include "ngx_healthcheck_requests.h"

typedef ngx_healthcheck_reqmng_t reqmng_ctx_t;

typedef void (*req_complete_fn)(reqmng_ctx_t *ctx);

typedef struct req_ctx_s {
    ngx_pool_t             *pool;
    ngx_peer_connection_t   conn;
    ngx_buf_t              *send_data;
    ngx_buf_t              *recv_data;

    ngx_int_t               result;
    req_complete_fn         on_complete;
} req_ctx_t;

typedef size_t (*reqmng_generator_fn)(reqmng_ctx_t *ctx, u_char *data, size_t size);

struct ngx_healthcheck_reqmng_s {
    ngx_uint_t                            module_type;
    ngx_uint_t                            proto_type;
    ngx_addr_t                           *addr;
    reqmng_generator_fn                   req_generator;
    ngx_event_t                           timer_wait;
    ngx_pool_t                           *pool;
    ngx_log_t                            *log;
    ngx_ssl_t                            *ssl;

    ngx_msec_t                            tmout_intv;
    ngx_msec_t                            tmout_conn;
    ngx_msec_t                            tmout_write;
    ngx_msec_t                            tmout_read;

    ngx_regex_t                          *regex_h1_status;
    ngx_regex_t                          *regex_h1_header;
    req_ctx_t                             req_ctx;

    ngx_healthcheck_reqmng_on_complete_f  on_complete;
    void                                 *u_data;
};

/* ================ UDP/TCP/TLS stream processor ================== */

#define REQ_DATA_INIT_SIZE    1024
#define REQ_DATA_MAX_SIZE    ( 256 * 1024)

static ngx_int_t _req_start (reqmng_ctx_t *ctx);

static ngx_int_t _req_ssl_init(reqmng_ctx_t *ctx);
static void      _req_ssl_handshake_on_complete(ngx_connection_t *c);

static void      _req_on_write (ngx_event_t  *wev);
static void      _req_on_read  (ngx_event_t  *rev);
static ngx_int_t _req_rd_resize(reqmng_ctx_t *ctx);
static void      _req_finalize (reqmng_ctx_t *ctx, ngx_int_t rc);

static ngx_int_t
_req_start(reqmng_ctx_t *ctx)
{
    ctx->req_ctx.result    = NGX_EAGAIN;
    ctx->req_ctx.recv_data = NULL;

    ctx->req_ctx.conn = (ngx_peer_connection_t) {
        .sockaddr = ctx->addr->sockaddr,
        .socklen = ctx->addr->socklen,
        .name = &ctx->addr->name,
        .type = ctx->proto_type == NGX_HEALTHCHECK_PROTO_UDP ? SOCK_DGRAM : SOCK_STREAM,
        .get = ngx_event_get_peer,
        .log = ctx->log,
        .log_error = NGX_ERROR_ERR
    };
    ngx_int_t rc = ngx_event_connect_peer(&ctx->req_ctx.conn);

    if (rc == NGX_ERROR || rc == NGX_BUSY || rc == NGX_DECLINED) {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0,
                      "req_start:: peer connection doesn't initialized properly");
        _req_finalize(ctx, NGX_ERROR);
        return NGX_ERROR;
    }
    ngx_connection_t *conn = ctx->req_ctx.conn.connection;
    conn->data = ctx;
    conn->pool = ctx->req_ctx.pool;
    conn->write->handler = _req_on_write;
    conn->read->handler  = _req_on_read;

    ngx_add_timer(conn->write, ctx->tmout_conn);
    ngx_add_timer(conn->read,  ctx->tmout_conn);

    if (ctx->ssl) {
        if (rc == NGX_OK) {
            if (_req_ssl_init(ctx) != NGX_OK) {
                _req_finalize(ctx, NGX_ERROR);
                return NGX_ERROR;
            }
        }
        return NGX_OK;
    }

    if (rc == NGX_OK) {
        _req_on_write(conn->write);
    }
    return NGX_OK;
}

static ngx_int_t
_req_ssl_init(reqmng_ctx_t *ctx)
{
    ngx_connection_t  *c = ctx->req_ctx.conn.connection;

    if (ngx_ssl_create_connection(ctx->ssl, c,
                                  NGX_SSL_BUFFER | NGX_SSL_CLIENT) != NGX_OK)  {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0,
                      "_req_ssl_init:: ngx_ssl_create_connection failed");
        return NGX_ERROR;
    }
    if (ctx->addr->name.len > 0) {
        if (SSL_set_tlsext_host_name(c->ssl->connection,
                                     (char *) ctx->addr->name.data) == 0) {
            ngx_ssl_error(NGX_LOG_ERR, ctx->log, 0,
                          "_req_ssl_init:: SNI check on \"%V\" was failed", &ctx->addr->name);
            return NGX_ERROR;
        }
    }
    ngx_int_t rc = ngx_ssl_handshake(c);

    if (rc == NGX_AGAIN) {
        c->ssl->handler = _req_ssl_handshake_on_complete;
        return NGX_OK;

    } else if (rc != NGX_OK) {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0,
                      "_req_ssl_init:: handshake failed with %V", ctx->req_ctx.conn.name);
        return NGX_ERROR;
    } else {
        _req_ssl_handshake_on_complete(c);
        return NGX_OK;
    }
}

static void
_req_ssl_handshake_on_complete(ngx_connection_t *c)
{
    reqmng_ctx_t *ctx = c->data;

    if (!c->ssl->handshaked) {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0,
                      "_req_ssl_handshake_on_complete:: failed with %V", ctx->req_ctx.conn.name);
        _req_finalize(ctx, NGX_ERROR);
        return;
    }

    c->write->handler = _req_on_write;
    c->read->handler  = _req_on_read;

    if (c->write->timer_set) {
        ngx_del_timer(c->write);
    }
    ngx_add_timer(c->write, ctx->tmout_write);

    _req_on_write(c->write);
}

static void
_req_on_write(ngx_event_t  *wev)
{
    ngx_connection_t *c   = wev->data;
    reqmng_ctx_t     *ctx = c->data;

    if (wev->timedout) {
        ngx_log_error(NGX_LOG_ERR, wev->log, NGX_ETIMEDOUT,
                      "_req_on_write:: connect/send timeout to %V", ctx->req_ctx.conn.name);
        _req_finalize(ctx, NGX_ETIMEDOUT);
        return;
    }

    if (ctx->ssl) {
        if (!c->ssl) {
            if (_req_ssl_init(ctx) != NGX_OK) {
                _req_finalize(ctx, NGX_ERROR);
            }
            return;
        }
        if (!c->ssl->handshaked) {
            return;
        }
    }

    ssize_t size = ctx->req_ctx.send_data->last - ctx->req_ctx.send_data->pos;
    ssize_t sent = c->send(c, ctx->req_ctx.send_data->pos, size);

    if (sent == NGX_ERROR) {
        _req_finalize(ctx, NGX_ERROR);
        return;
    }
    if (sent > 0) {
        ctx->req_ctx.send_data->pos += sent;

        if ((size_t) sent == (size_t) size) {
            /* all data was sent */
            if (wev->timer_set) {
                ngx_del_timer(wev);
            }
            wev->handler = ngx_http_empty_handler;

            ngx_add_timer(c->read, ctx->tmout_read);

            if (ngx_handle_write_event(wev, 0) != NGX_OK) {
                _req_finalize(ctx, NGX_ERROR);
            }
            return;
        }
    }

    if (!wev->timer_set) {
        ngx_add_timer(wev, ctx->tmout_write);
    }

    if (ngx_handle_write_event(wev, 0) != NGX_OK) {
        _req_finalize(ctx, NGX_ERROR);
    }
}

static void
_req_on_read(ngx_event_t  *rev)
{
    ngx_connection_t  *c = rev->data;
    reqmng_ctx_t      *ctx = c->data;

    if (rev->timedout) {
        if (!ctx->req_ctx.recv_data || ctx->req_ctx.recv_data->last == ctx->req_ctx.recv_data->end) {
            ngx_log_error(NGX_LOG_ERR, rev->log, NGX_ETIMEDOUT,
                          "_req_on_read:: read timeout from %V", ctx->req_ctx.conn.name);
            _req_finalize(ctx, NGX_ETIMEDOUT);
        } else {
            _req_finalize(ctx, NGX_OK);
        }
        return;
    }

    for ( ;; ) {
        if (!ctx->req_ctx.recv_data || ctx->req_ctx.recv_data->last == ctx->req_ctx.recv_data->end) {
            if (_req_rd_resize(ctx) != NGX_OK) {
                _req_finalize(ctx, NGX_ERROR);
                return;
            }
        }
        ssize_t size = ctx->req_ctx.recv_data->end - ctx->req_ctx.recv_data->last;
        ssize_t recv = c->recv(c, ctx->req_ctx.recv_data->last, size);

        if (recv > 0) {
            ctx->req_ctx.recv_data->last += recv;
            continue;
        }

        if (recv == NGX_AGAIN) {
            if (ngx_handle_read_event(rev, 0) != NGX_OK) {
                _req_finalize(ctx, NGX_ERROR);
            }
            return;
        }

        if (recv == 0) {
            size_t len = (ctx->req_ctx.recv_data) ? (ctx->req_ctx.recv_data->last - ctx->req_ctx.recv_data->pos) : 0;
            _req_finalize(ctx, len > 0 ? NGX_OK : NGX_ERROR);
            return;
        }

        _req_finalize(ctx, NGX_ERROR);
        return;
    }
}

static ngx_int_t
_req_rd_resize(reqmng_ctx_t *ctx)
{
    if (ctx->req_ctx.recv_data == NULL) {
        if ((ctx->req_ctx.recv_data = ngx_create_temp_buf(ctx->req_ctx.pool, REQ_DATA_INIT_SIZE)) == NULL) {
            ngx_log_error(NGX_LOG_ERR, ngx_cycle->log, 0,
                          "_req_rd_resize:: can't create temporary buffer");
            return NGX_ERROR;
        }
        return NGX_OK;
    }
    size_t new_size = (ctx->req_ctx.recv_data->end - ctx->req_ctx.recv_data->start) * 2;

    if (new_size > REQ_DATA_MAX_SIZE) {
        ngx_log_error(NGX_LOG_ERR, ngx_cycle->log, 0,
                      "_req_rd_resize:: response too large (>%uz)",
                      (size_t) REQ_DATA_MAX_SIZE);
        return NGX_ERROR;
    }

    ngx_buf_t *new_buf = ngx_create_temp_buf(ctx->req_ctx.pool, new_size);
    if (new_buf == NULL) {
        ngx_log_error(NGX_LOG_ERR, ngx_cycle->log, 0,
                      "_req_rd_resize:: can't create temporary buffer");
        return NGX_ERROR;
    }
    if (ctx->req_ctx.recv_data->last > ctx->req_ctx.recv_data->pos) {
        new_buf->last = ngx_cpymem(new_buf->pos, ctx->req_ctx.recv_data->pos,
                                   ctx->req_ctx.recv_data->last - ctx->req_ctx.recv_data->pos);
    }

    ctx->req_ctx.recv_data = new_buf;
    return NGX_OK;
}

static void
_req_finalize(reqmng_ctx_t *ctx, ngx_int_t rc)
{
    if (!ctx) {
        return;
    }
    ctx->req_ctx.result = rc;
    if ((ctx->req_ctx.result == NGX_OK) &&
        (!ctx->req_ctx.recv_data || (ctx->req_ctx.recv_data->last == ctx->req_ctx.recv_data->pos))) {
        ctx->req_ctx.result = NGX_DECLINED;
    }
    if (ctx->req_ctx.conn.connection) {
        ngx_close_connection(ctx->req_ctx.conn.connection);
        ctx->req_ctx.conn.connection = NULL;
    }
    if (ctx->req_ctx.on_complete) {
        ctx->req_ctx.on_complete(ctx);
    }
    if (ctx->req_ctx.pool) {
        ngx_destroy_pool(ctx->req_ctx.pool);
    }
}

/* ================ Common Management ================== */

static size_t
_reqmng_udp_generate(reqmng_ctx_t *ctx, u_char *data, size_t size)
{
    const char *req_data = "UDP Request";
    size_t req_data_len = ngx_strlen(req_data);

    if (data && (size >= req_data_len)) {
        (void) ngx_cpymem(data, req_data, req_data_len);
    }
    return req_data_len;
}

static size_t
_reqmng_tcp_generate(reqmng_ctx_t *ctx, u_char *data, size_t size)
{
    const char *req_data = "TCP Request";
    size_t req_data_len = ngx_strlen(req_data);

    if (data && (size >= req_data_len)) {
        (void) ngx_cpymem(data, req_data, req_data_len);
    }
    return req_data_len;
}

static size_t
_reqmng_http_generate(reqmng_ctx_t *ctx, u_char *data, size_t size)
{
    char *req_data = ""
        "GET /api/health HTTP/1.1"                  "\r\n"
        "Host: 127.0.0.1"                           "\r\n"
        "User-Agent: nginx-healthcheck"             "\r\n"
        "Connection: close"                         "\r\n\r\n";
    size_t req_data_len = ngx_strlen(req_data);

    if (data && (size >= req_data_len)) {
        (void) ngx_cpymem(data, req_data, req_data_len);
    }
    return req_data_len;
}

static size_t
_reqmng_grpc_generate(reqmng_ctx_t *ctx, u_char *data, size_t size)
{
    uint8_t req_data[] = {
        /* ----- HTTP/2 connection preface (24 bytes) -----                     */
        0x50, 0x52, 0x49, 0x20, 0x2a, 0x20, 0x48, 0x54,  /* "PRI * HT"          */
        0x54, 0x50, 0x2f, 0x32, 0x2e, 0x30, 0x0d, 0x0a,  /* "TP/2.0\r\n"        */
        0x0d, 0x0a, 0x53, 0x4d, 0x0d, 0x0a, 0x0d, 0x0a,  /* "\r\nSM\r\n\r\n"    */

        /* ----- SETTINGS frame: length=0, type=0x04, flags=0, stream=0 -----   */
        0x00, 0x00, 0x00,                                /* length = 0          */
        0x04,                                            /* type = SETTINGS     */
        0x00,                                            /* flags = 0           */
        0x00, 0x00, 0x00, 0x00,                          /* stream id = 0       */

        /* ----- HEADERS frame: stream=1, END_HEADERS (0x04) -----              */
        0x00, 0x00, 0x88,                                /* length = 136        */
        0x01,                                            /* type = HEADERS      */
        0x04,                                            /* flags = END_HEADERS */
        0x00, 0x00, 0x00, 0x01,                          /* stream id = 1       */

        /* HPACK literals (without indexing, no Huffman) */
        /* :method = POST */
        0x00, 0x07, 0x3a, 0x6d, 0x65, 0x74, 0x68, 0x6f, 0x64,
        0x04, 0x50, 0x4f, 0x53, 0x54,

        /* :path = /grpc.health.v1.Health/Check */
        0x00, 0x05, 0x3a, 0x70, 0x61, 0x74, 0x68,
        0x1c, 0x2f, 0x67, 0x72, 0x70, 0x63, 0x2e, 0x68, 0x65,
        0x61, 0x6c, 0x74, 0x68, 0x2e, 0x76, 0x31, 0x2e, 0x48,
        0x65, 0x61, 0x6c, 0x74, 0x68, 0x2f, 0x43, 0x68, 0x65,
        0x63, 0x6b,

        /* :scheme = http */
        0x00, 0x07, 0x3a, 0x73, 0x63, 0x68, 0x65, 0x6d, 0x65,
        0x04, 0x68, 0x74, 0x74, 0x70,

        /* :authority = 127.0.0.1:50051 */
        0x00, 0x0a, 0x3a, 0x61, 0x75, 0x74, 0x68, 0x6f, 0x72,
        0x69, 0x74, 0x79,
        0x0e, 0x31, 0x32, 0x37, 0x2e, 0x30, 0x2e, 0x30, 0x2e,
        0x31, 0x3a, 0x35, 0x30, 0x30, 0x35, 0x31,

        /* content-type = application/grpc */
        0x00, 0x0c, 0x63, 0x6f, 0x6e, 0x74, 0x65, 0x6e, 0x74,
        0x2d, 0x74, 0x79, 0x70, 0x65,
        0x10, 0x61, 0x70, 0x70, 0x6c, 0x69, 0x63, 0x61, 0x74,
        0x69, 0x6f, 0x6e, 0x2f, 0x67, 0x72, 0x70, 0x63,

        /* te = trailers */
        0x00, 0x02, 0x74, 0x65,
        0x08, 0x74, 0x72, 0x61, 0x69, 0x6c, 0x65, 0x72, 0x73,

        /* ----- DATA frame: stream=1, END_STREAM (0x01) -----                  */
        /* empty HealthCheckRequest: compressed=0, msg_len=0                    */
        0x00, 0x00, 0x05,                                /* length = 5          */
        0x00,                                            /* type = DATA         */
        0x01,                                            /* flags = END_STREAM  */
        0x00, 0x00, 0x00, 0x01,                          /* stream id = 1       */
        0x00,                                            /* compressed flag = 0 */
        0x00, 0x00, 0x00, 0x00                           /* message length = 0 (empty protobuf) */
    };
    size_t req_data_len = sizeof(req_data);

    if (data && (size >= req_data_len)) {
        (void) ngx_cpymem(data, req_data, req_data_len);
    }
    return req_data_len;
}

static void
_reqmng_on_complete(reqmng_ctx_t *ctx)
{
    if (ctx->on_complete) {
        ngx_healthcheck_reqmng_info_t info = {
            .module_type = ctx->module_type,
            .proto_type  = ctx->proto_type,
            .addr        = ctx->addr,
            .reqmng      = ctx,
            .result      = ctx->req_ctx.result,
            .u_data      = ctx->u_data
        };
        ctx->on_complete(&info);
    }
}

static void
_reqmng_udp_on_complete(reqmng_ctx_t *ctx)
{
    if (ctx->req_ctx.result == NGX_OK && ctx->req_ctx.recv_data) {
        size_t len = ctx->req_ctx.recv_data->last - ctx->req_ctx.recv_data->pos;

        ngx_log_error(NGX_LOG_ERR, ctx->log, 0, "_reqmng_udp_on_complete:: %V -> %uz bytes: \"%*s\"",
                      &ctx->addr->name, len, len, ctx->req_ctx.recv_data->pos);
        _reqmng_on_complete(ctx);
    } else {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0, "_reqmng_udp_on_complete:: %V failed, result=%i",
                      &ctx->addr->name, ctx->req_ctx.result);
        _reqmng_on_complete(ctx);
    }
}

static void
_reqmng_tcp_on_complete(reqmng_ctx_t *ctx)
{
    if (ctx->req_ctx.result == NGX_OK && ctx->req_ctx.recv_data) {
        size_t len = ctx->req_ctx.recv_data->last - ctx->req_ctx.recv_data->pos;

        ngx_log_error(NGX_LOG_ERR, ctx->log, 0, "_reqmng_tcp_on_complete:: %V -> %uz bytes: \"%*s\"",
                      &ctx->addr->name, len, len, ctx->req_ctx.recv_data->pos);
        _reqmng_on_complete(ctx);
    } else {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0, "_reqmng_tcp_on_complete:: %V failed, result=%i",
                      &ctx->addr->name, ctx->req_ctx.result);
        _reqmng_on_complete(ctx);
    }
}

static void
_reqmng_http_on_complete(reqmng_ctx_t *ctx)
{
    ngx_buf_t *buf = ctx->req_ctx.recv_data;

    if (ctx->req_ctx.result == NGX_OK) {
        ngx_uint_t iline = 0;
        u_char *pos = buf->pos;
        u_char *tok = NULL;
        for (; (tok = ngx_strlcasestrn(pos, buf->last, (u_char *)"\r\n", 2 - 1)); iline++) {
            ngx_str_t line = { .len = tok - pos, .data = pos };
            pos = tok + 2;

            if ((iline == 0) && line.len) {
                int caps[12];
                ngx_int_t rc = ngx_regex_exec(ctx->regex_h1_status, &line, caps, 12);

                if (rc == 4) {
                    ngx_str_t version = { .data = line.data + caps[2], .len = (size_t)(caps[3] - caps[2]) };
                    ngx_str_t code =    { .data = line.data + caps[4], .len = (size_t)(caps[5] - caps[4]) };
                    ngx_str_t reason =  { .data = line.data + caps[6], .len = (size_t)(caps[7] - caps[6]) };
                    ngx_log_error(NGX_LOG_ERR, ctx->log, 0,
                                  "_reqmng_http_on_complete:: version: \"%V\", code: \"%V\", reason: \"%V\"",
                                  &version, &code, &reason);
                } else {
                    tok = NULL;
                    break;
                }
            } else if (line.len) {
                int caps[9];
                ngx_int_t rc = ngx_regex_exec(ctx->regex_h1_header, &line, caps, 9);

                if (rc == 3) {
                    ngx_str_t name  = { .data = line.data + caps[2], .len = (size_t)(caps[3] - caps[2]) };
                    ngx_str_t value = { .data = line.data + caps[4], .len = (size_t)(caps[5] - caps[4]) };
                    ngx_log_error(NGX_LOG_ERR, ctx->log, 0,
                                  "_reqmng_http_on_complete:: header name: \"%V\", header value: \"%V\"",
                                  &name, &value);
                } else {
                    tok = NULL;
                    break;
                }
            } else {
                ngx_str_t line = { .len = buf->last - pos, .data = pos };
                ngx_log_error(NGX_LOG_ERR, ctx->log, 0, "_reqmng_http_on_complete:: body: \"%V\"", &line);
                break;
            }
        }
        if (!tok) {
            size_t len = buf->last - buf->pos;
            ngx_log_error(NGX_LOG_ERR, ctx->log, 0,
                          "_reqmng_http_on_complete:: unexpected HTTP response from \"%V\": \"%*s\"",
                          &ctx->addr->name, len, buf->pos);
            ctx->req_ctx.result = NGX_ERROR;
        }
        _reqmng_on_complete(ctx);
    } else {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0, "_reqmng_http_on_complete:: %V failed, result=%i",
                      &ctx->addr->name, ctx->req_ctx.result);
        _reqmng_on_complete(ctx);
    }
}

static void
_reqmng_grpc_on_complete(reqmng_ctx_t *ctx)
{
    if (ctx->req_ctx.result == NGX_OK) {
        size_t  len = ctx->req_ctx.recv_data->last - ctx->req_ctx.recv_data->pos;
        u_char *buf = ctx->req_ctx.recv_data->pos;

        //ngx_log_error(NGX_LOG_ERR, ctx->log, 0, "_reqmng_grpc_on_complete:: %V -> %uz bytes: \"%*s\"",
        //              &ctx->addr->name, len, len, ctx->reqtcp.recv_data->pos);

        size_t    ichar = 0;
        ngx_int_t serving = -1;

        /* Skip HTTP/2 connection preface if present (server should not send it,
           but be tolerant if client buffer still has leftover). */
        static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
        if (len >= 24 && memcmp(buf, preface, 24) == 0) {
            ichar = 24;
        }

        while (ichar + 9 <= len) {
            uint32_t flen = ((uint32_t)buf[ichar] << 16) |
                            ((uint32_t)buf[ichar + 1] << 8) |
                            (uint32_t)buf[ichar + 2];
            unsigned char ftype = buf[ichar + 3];

            if (flen > 16384) {
                break;
            }
            if (ichar + 9 + flen > len) {
                break; /* incomplete frame */
            }
            /* DATA frame (type 0x00) */
            if (ftype == 0x00) {
                const unsigned char *p = buf + ichar + 9;
                size_t plen = flen;

                /* Need at least: 1 + 4 + 2 = 7 bytes for 08 <status> */
                if (plen >= 7 && p[0] == 0x00) {
                    uint32_t msg_len = ((uint32_t)p[1] << 24) |
                                       ((uint32_t)p[2] << 16) |
                                       ((uint32_t)p[3] << 8) |
                                       (uint32_t)p[4];
                    if (5 + msg_len <= plen && msg_len >= 2 && p[5] == 0x08) {
                        serving = (ngx_int_t)p[6]; /* serving byte */
                        break;
                    }
                }

                /* Fallback: scan for protobuf pattern 08 <status> in this frame */
                for (size_t k = 0; k + 1 < plen; k++) {
                    if (p[k] == 0x08 && p[k + 1] <= 3) {
                        serving = (int)p[k + 1];
                        break;
                    }
                }
            }
            ichar += 9 + flen;
        }
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0, "_reqmng_grpc_on_complete:: grpc serving: %i", serving);

        ctx->req_ctx.result = serving == 1 ? NGX_OK : NGX_ERROR;
        _reqmng_on_complete(ctx);
    } else {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0, "_reqmng_grpc_on_complete:: %V failed, result=%i",
                      &ctx->addr->name, ctx->req_ctx.result);
        _reqmng_on_complete(ctx);
    }
}

static void
_reqmng_on_time(ngx_event_t *tev)
{
    reqmng_ctx_t *ctx = tev->data;

    if ((ctx->req_ctx.pool = ngx_create_pool(REQ_DATA_INIT_SIZE * 2, ctx->log)) == NULL) {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0,
                      "_reqmng_on_time:: can't create connection memory pool");
        goto next_timer;
    }
    size_t send_size = ctx->req_generator(ctx, NULL, 0);
    if (!send_size) {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0, "_reqmng_on_time:: can't generate request");
        goto next_timer;
    }
    if ((ctx->req_ctx.send_data = ngx_create_temp_buf(ctx->req_ctx.pool, send_size)) == NULL) {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0,
                      "_reqmng_on_time:: can't create temporary buffer");
        _req_finalize(ctx, NGX_ERROR);
        goto next_timer;
    }
    ctx->req_ctx.send_data->last = ctx->req_ctx.send_data->pos +
                                  ctx->req_generator(ctx, ctx->req_ctx.send_data->pos, send_size);
    _req_start(ctx);

next_timer:
    if (!ngx_exiting && !ngx_terminate) {
        ngx_add_timer(&ctx->timer_wait, ctx->tmout_intv);
    }
}

ngx_int_t
ngx_healthcheck_reqmng_init(ngx_healthcheck_reqmng_t **reqmng, ngx_healthcheck_reqmng_conf_t *conf)
{
    *reqmng = ngx_pcalloc(conf->cycle->pool, sizeof(ngx_healthcheck_reqmng_t));
    if (! *reqmng) {
        ngx_log_error(NGX_LOG_EMERG, conf->cycle->log, 0,
                      "ngx_healthcheck_reqmng_init:: ngx_pcalloc allocation failed");
        return NGX_ERROR;
    }
    **reqmng = (ngx_healthcheck_reqmng_t) {
        .module_type = conf->module_type,
        .proto_type  = conf->proto_type,
        .addr        = conf->addr,
        .pool        = conf->cycle->pool,
        .log         = conf->cycle->log,
        .ssl         = conf->ssl,
        .tmout_intv  = 2000,
        .tmout_conn  = 1000,
        .tmout_write = 200,
        .tmout_read  = 200,
        .on_complete = conf->on_complete,
        .u_data      = conf->u_data
    };
    (*reqmng)->timer_wait = (ngx_event_t) {
        .log     = conf->cycle->log,
        .handler = _reqmng_on_time,
        .data    = *reqmng
    };

    switch ((*reqmng)->proto_type) {
        case NGX_HEALTHCHECK_PROTO_UDP:
            (*reqmng)->ssl = NULL;
            (*reqmng)->req_generator = _reqmng_udp_generate;
            (*reqmng)->req_ctx.on_complete = _reqmng_udp_on_complete;
            break;
        case NGX_HEALTHCHECK_PROTO_TCP:
        case NGX_HEALTHCHECK_PROTO_TLS:
            (*reqmng)->ssl = (*reqmng)->proto_type == NGX_HEALTHCHECK_PROTO_TCP ? NULL : (*reqmng)->ssl;
            (*reqmng)->proto_type = NGX_HEALTHCHECK_PROTO_TCP;
            (*reqmng)->req_generator = _reqmng_tcp_generate;
            (*reqmng)->req_ctx.on_complete = _reqmng_tcp_on_complete;
            break;
        case NGX_HEALTHCHECK_PROTO_HTTP:
        case NGX_HEALTHCHECK_PROTO_HTTPS:
            (*reqmng)->ssl = (*reqmng)->proto_type == NGX_HEALTHCHECK_PROTO_HTTP ? NULL : (*reqmng)->ssl;
            (*reqmng)->proto_type = NGX_HEALTHCHECK_PROTO_HTTP;
            (*reqmng)->req_generator = _reqmng_http_generate;
            (*reqmng)->req_ctx.on_complete = _reqmng_http_on_complete;
            break;
        case NGX_HEALTHCHECK_PROTO_GRPC:
        case NGX_HEALTHCHECK_PROTO_GRPCS:
            (*reqmng)->ssl = (*reqmng)->proto_type == NGX_HEALTHCHECK_PROTO_GRPC ? NULL : (*reqmng)->ssl;
            (*reqmng)->proto_type = NGX_HEALTHCHECK_PROTO_GRPC;
            (*reqmng)->req_generator = _reqmng_grpc_generate;
            (*reqmng)->req_ctx.on_complete = _reqmng_grpc_on_complete;
            break;
        default:
            return NGX_ERROR;
    }

    ngx_regex_compile_t rc = (ngx_regex_compile_t) {
        .pool = (*reqmng)->pool,
        .options = NGX_REGEX_CASELESS,
    };
    rc.pattern = (ngx_str_t) ngx_string("^HTTP/([0-9.]+) ([0-9]{3}) (.*)$");
    if (ngx_regex_compile(&rc) != NGX_OK) {
        ngx_log_error(NGX_LOG_ERR, (*reqmng)->log, 0,
                      "ngx_healthcheck_reqmng_init:: can't compile regex pattern: \"%V\"", &rc.err);
        return NGX_ERROR;
    }
    (*reqmng)->regex_h1_status = rc.regex;

    rc.pattern = (ngx_str_t) ngx_string("^([^:]+):[ ]*(.*)$");
    if (ngx_regex_compile(&rc) != NGX_OK) {
        ngx_log_error(NGX_LOG_ERR, (*reqmng)->log, 0,
                      "ngx_healthcheck_reqmng_init:: can't compile regex pattern: \"%V\"", &rc.err);
        return NGX_ERROR;
    }
    (*reqmng)->regex_h1_header = rc.regex;

    ngx_add_timer(&(*reqmng)->timer_wait, (*reqmng)->tmout_intv);

    return NGX_OK;
}

ngx_int_t
ngx_healthcheck_reqmng_destroy(ngx_healthcheck_reqmng_t *reqmng)
{
    if (reqmng->timer_wait.timer_set) {
        ngx_del_timer(&reqmng->timer_wait);
    }
    return NGX_OK;
}


