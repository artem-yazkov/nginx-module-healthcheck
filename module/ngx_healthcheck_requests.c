#include "ngx_healthcheck_requests.h"

typedef ngx_healthcheck_reqmng_t reqmng_ctx_t;

typedef void (*req_complete_fn)(reqmng_ctx_t *ctx);

typedef size_t (*reqmng_generator_fn)(reqmng_ctx_t *ctx, u_char *data, size_t size);

struct ngx_healthcheck_reqmng_s {
    ngx_uint_t                            module_type;
    ngx_healthcheck_http_hc_t            *hc_http;
    ngx_healthcheck_stream_hc_t          *hc_stream;

    ngx_log_t                            *log;
    ngx_ssl_t                            *ssl;
    ngx_pool_t                           *pool;
    ngx_peer_connection_t                 conn;

    ngx_buf_t                            *send_data;
    ngx_buf_t                            *recv_data;

    ngx_uint_t                            proto_type;
    struct sockaddr_storage               sockaddr;
    socklen_t                             socklen;
    ngx_str_t                             conn_name;   /* "IP:port" for logging */
    ngx_str_t                             host;        /* "IP" or hostname without port (Host/SNI/:authority) */

    reqmng_generator_fn                   req_generator;
    ngx_event_t                           timer_wait;

    ngx_msec_t                            tmout_conn;
    ngx_msec_t                            tmout_write;
    ngx_msec_t                            tmout_read;

    ngx_int_t                             result;
    req_complete_fn                       on_complete;

    ngx_healthcheck_reqmng_on_complete_f  u_on_complete;
    void                                 *u_data_ctx;
    void                                 *u_data_pool;
    void                                 *u_data;

    /* zone lifetime guard: skip SHM if slot changed/zeroed */
    ngx_uint_t                            zone_epoch;
    ngx_uint_t                           *zone_epoch_slot;

    ngx_queue_t                           link;         /* active probe list */
    unsigned                              finalized:1;  /* prevents double _req_finalize */
    unsigned                              in_queue:1;
};

/* process-local list of in-flight probes (for exit_process cancel) */
static ngx_queue_t  ngx_hc_active_probes;
static ngx_uint_t   ngx_hc_active_probes_init = 0;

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

/* Neutral empty handler - safe for both HTTP and stream builds. */
static void
_req_empty_handler(ngx_event_t *ev)
{
    (void) ev;
}

static ngx_int_t
_req_start(ngx_healthcheck_reqmng_t *ctx)
{
    ctx->result    = NGX_EAGAIN;
    ctx->recv_data = NULL;

    ctx->conn = (ngx_peer_connection_t) {
        .sockaddr  = (struct sockaddr *) &ctx->sockaddr,
        .socklen   =  ctx->socklen,
        .name      = &ctx->conn_name,
        .type      =  ctx->proto_type == NGX_HEALTHCHECK_PROTO_UDP ? SOCK_DGRAM : SOCK_STREAM,
        .get       =  ngx_event_get_peer,
        .log       =  ctx->log,
        .log_error =  NGX_ERROR_ERR
    };
    ngx_int_t rc = ngx_event_connect_peer(&ctx->conn);

    if (rc == NGX_ERROR || rc == NGX_BUSY || rc == NGX_DECLINED) {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0,
                      "req_start:: peer connection doesn't initialized properly");
        _req_finalize(ctx, NGX_ERROR);
        return NGX_ERROR;
    }
    ngx_connection_t *conn = ctx->conn.connection;
    conn->data = ctx;
    conn->pool = ctx->pool;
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
    ngx_connection_t  *c = ctx->conn.connection;
    ngx_uint_t         i;
    ngx_uint_t         is_ip = 1;

    if (ngx_ssl_create_connection(ctx->ssl, c,
                                  NGX_SSL_BUFFER | NGX_SSL_CLIENT) != NGX_OK)  {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0,
                      "_req_ssl_init:: ngx_ssl_create_connection failed");
        return NGX_ERROR;
    }

    /*
     * SNI: use host without port.  Skip pure numeric IPs — many servers
     * reject IP-literal SNI and the handshake would fail for no good reason.
     * Hostname-looking strings (contain a letter) get SNI set.
     */
    if (ctx->host.len > 0) {
        for (i = 0; i < ctx->host.len; i++) {
            u_char ch = ctx->host.data[i];
            if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')) {
                is_ip = 0;
                break;
            }
        }
        if (!is_ip) {
            if (SSL_set_tlsext_host_name(c->ssl->connection,
                                         (char *) ctx->host.data) == 0) {
                ngx_ssl_error(NGX_LOG_ERR, ctx->log, 0,
                              "_req_ssl_init:: SNI on \"%V\" failed",
                              &ctx->host);
                return NGX_ERROR;
            }
        }
    }

    ngx_int_t rc = ngx_ssl_handshake(c);

    if (rc == NGX_AGAIN) {
        c->ssl->handler = _req_ssl_handshake_on_complete;
        return NGX_OK;

    } else if (rc != NGX_OK) {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0,
                      "_req_ssl_init:: handshake failed with %V", &ctx->conn_name);
        return NGX_ERROR;
    } else {
        _req_ssl_handshake_on_complete(c);
        return NGX_OK;
    }
}

static void
_req_ssl_handshake_on_complete(ngx_connection_t *c)
{
    reqmng_ctx_t *ctx;

    if (c == NULL || c->data == NULL) {
        return;
    }
    ctx = c->data;

    if (!c->ssl || !c->ssl->handshaked) {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0,
                      "_req_ssl_handshake_on_complete:: failed with %V", &ctx->conn_name);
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
    ngx_connection_t *c;
    reqmng_ctx_t     *ctx;
    ssize_t           size, sent;

    c = wev->data;
    if (c == NULL || c->data == NULL) {
        return;
    }
    ctx = c->data;

    if (wev->timedout) {
        ngx_log_debug(NGX_LOG_DEBUG_HTTP, wev->log, NGX_ETIMEDOUT,
                      "_req_on_write:: connect/send timeout to %V", &ctx->conn_name);
        _req_finalize(ctx, NGX_ETIMEDOUT);
        return;
    }

    if (c->error || wev->error) {
        _req_finalize(ctx, NGX_ERROR);
        return;
    }

    /*
     * Detect failed non-blocking connect via SO_ERROR.
     * Required for the pure-TCP success-after-connect path (no send()),
     * and as a portable fallback when the event module has not yet
     * marked c->error / wev->error.  Only check while nothing has been
     * written yet — after the first successful send the socket is known
     * to be connected.
     */
    if (ctx->send_data == NULL
        || ctx->send_data->pos == ctx->send_data->start)
    {
        int        err;
        socklen_t  len = sizeof(int);

        err = 0;
        if (getsockopt(c->fd, SOL_SOCKET, SO_ERROR, (void *) &err, &len)
            == -1)
        {
            err = ngx_socket_errno;
        }
        if (err) {
            ngx_log_debug(NGX_LOG_DEBUG_HTTP, wev->log, err,
                          "_req_on_write:: connect failed to %V",
                          &ctx->conn_name);
            _req_finalize(ctx, NGX_ERROR);
            return;
        }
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

    if (ctx->send_data == NULL) {
        _req_finalize(ctx, NGX_ERROR);
        return;
    }

    size = ctx->send_data->last - ctx->send_data->pos;

    if (size == 0) {
        ngx_healthcheck_stream_match_t *m;

        if (wev->timer_set) {
            ngx_del_timer(wev);
        }

        m = (ctx->hc_stream) ? ctx->hc_stream->match : NULL;

        /* TCP/TLS connect-only: no match, or match with neither send nor expect */
        if (ctx->proto_type == NGX_HEALTHCHECK_PROTO_TCP
            && (m == NULL || (m->send.len == 0 && m->expect.nelts == 0)))
        {
            _req_finalize(ctx, NGX_OK);
            return;
        }

        /* match without send, with expect: server speaks first */
        if (m && m->send.len == 0 && m->expect.nelts > 0) {
            wev->handler = _req_empty_handler;
            ngx_add_timer(c->read, ctx->tmout_read);
            if (ngx_handle_read_event(c->read, 0) != NGX_OK) {
                _req_finalize(ctx, NGX_ERROR);
            }
            return;
        }

        _req_finalize(ctx, NGX_ERROR);
        return;
    }

    sent = c->send(c, ctx->send_data->pos, size);

    if (sent == NGX_ERROR) {
        _req_finalize(ctx, NGX_ERROR);
        return;
    }
    if (sent > 0) {
        ctx->send_data->pos += sent;

        if ((size_t) sent == (size_t) size) {
            /* all data was sent */
            if (wev->timer_set) {
                ngx_del_timer(wev);
            }
            wev->handler = _req_empty_handler;

            /* pure TCP without match: success right after connect */
            if (ctx->proto_type == NGX_HEALTHCHECK_PROTO_TCP
                && ctx->hc_stream && ctx->hc_stream->match == NULL)
            {
                _req_finalize(ctx, NGX_OK);
                return;
            }

            ngx_add_timer(c->read, ctx->tmout_read);

            if (ngx_handle_write_event(wev, 0) != NGX_OK) {
                _req_finalize(ctx, NGX_ERROR);
                return;
            }

            if (ngx_handle_read_event(c->read, 0) != NGX_OK) {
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
    ngx_connection_t  *c;
    reqmng_ctx_t      *ctx;
    ssize_t            size, n;

    c = rev->data;
    if (c == NULL || c->data == NULL) {
        return;
    }
    ctx = c->data;

    if (rev->timedout) {
        /* empty / missing buffer => fail; any received data => success */
        if (!ctx->recv_data
            || ctx->recv_data->last == ctx->recv_data->pos)
        {
            ngx_log_debug(NGX_LOG_DEBUG_HTTP, rev->log, NGX_ETIMEDOUT,
                          "_req_on_read:: read timeout from %V", &ctx->conn_name);
            _req_finalize(ctx, NGX_ETIMEDOUT);
        } else {
            _req_finalize(ctx, NGX_OK);
        }
        return;
    }

    if (c->error || rev->error) {
        _req_finalize(ctx, NGX_ERROR);
        return;
    }

    for ( ;; ) {
        if (!ctx->recv_data || ctx->recv_data->last == ctx->recv_data->end) {
            if (_req_rd_resize(ctx) != NGX_OK) {
                _req_finalize(ctx, NGX_ERROR);
                return;
            }
        }
        size = ctx->recv_data->end - ctx->recv_data->last;
        n = c->recv(c, ctx->recv_data->last, size);

        if (n > 0) {
            ctx->recv_data->last += n;
            continue;
        }

        if (n == NGX_AGAIN) {
            if (ngx_handle_read_event(rev, 0) != NGX_OK) {
                _req_finalize(ctx, NGX_ERROR);
            }
            return;
        }

        if (n == 0) {
            /* Clean close: OK for TCP/UDP; HTTP/gRPC re-check emptiness later. */
            _req_finalize(ctx, NGX_OK);
            return;
        }

        _req_finalize(ctx, NGX_ERROR);
        return;
    }
}

static ngx_int_t
_req_rd_resize(reqmng_ctx_t *ctx)
{
    if (ctx->recv_data == NULL) {
        if ((ctx->recv_data = ngx_create_temp_buf(ctx->pool, REQ_DATA_INIT_SIZE)) == NULL) {
            ngx_log_error(NGX_LOG_ERR, ngx_cycle->log, 0,
                          "_req_rd_resize:: can't create temporary buffer");
            return NGX_ERROR;
        }
        return NGX_OK;
    }
    size_t new_size = (ctx->recv_data->end - ctx->recv_data->start) * 2;

    if (new_size > REQ_DATA_MAX_SIZE) {
        ngx_log_error(NGX_LOG_ERR, ngx_cycle->log, 0,
                      "_req_rd_resize:: response too large (>%uz)",
                      (size_t) REQ_DATA_MAX_SIZE);
        return NGX_ERROR;
    }

    ngx_buf_t *new_buf = ngx_create_temp_buf(ctx->pool, new_size);
    if (new_buf == NULL) {
        ngx_log_error(NGX_LOG_ERR, ngx_cycle->log, 0,
                      "_req_rd_resize:: can't create temporary buffer");
        return NGX_ERROR;
    }
    if (ctx->recv_data->last > ctx->recv_data->pos) {
        new_buf->last = ngx_cpymem(new_buf->pos, ctx->recv_data->pos,
                                   ctx->recv_data->last - ctx->recv_data->pos);
    }

    ctx->recv_data = new_buf;
    return NGX_OK;
}

static void
_req_finalize(reqmng_ctx_t *ctx, ngx_int_t rc)
{
    ngx_pool_t        *pool;
    ngx_connection_t  *c;

    if (ctx == NULL || ctx->finalized) {
        return;
    }
    ctx->finalized = 1;

    if (ctx->in_queue) {
        ngx_queue_remove(&ctx->link);
        ctx->in_queue = 0;
    }

    ctx->result = rc;
    /* Empty body: fail for HTTP/gRPC; pure TCP may be empty; pure UDP is checked in on_complete. */
    if ((ctx->result == NGX_OK) &&
        (!ctx->recv_data || (ctx->recv_data->last == ctx->recv_data->pos)))
    {
        if (ctx->proto_type == NGX_HEALTHCHECK_PROTO_HTTP
            || ctx->proto_type == NGX_HEALTHCHECK_PROTO_GRPC)
        {
            ctx->result = NGX_DECLINED;
        }
    }

    /*
     * Disarm the connection before destroying the pool.
     * A sibling event (posted read/write/timer) must not touch ctx after
     * ngx_destroy_pool().  Setting c->data = NULL + empty handlers makes
     * any late invocation a no-op.
     */
    c = ctx->conn.connection;
    if (c) {
        c->data = NULL;

        if (c->read) {
            c->read->handler = _req_empty_handler;
            if (c->read->timer_set) {
                ngx_del_timer(c->read);
            }
        }
        if (c->write) {
            c->write->handler = _req_empty_handler;
            if (c->write->timer_set) {
                ngx_del_timer(c->write);
            }
        }

        ngx_close_connection(c);
        ctx->conn.connection = NULL;
    }

    /*
     * User / protocol completion callback must run while the pool
     * (and therefore ctx / conn_name / buffers) is still alive.
     */
    if (ctx->on_complete) {
        ctx->on_complete(ctx);
        ctx->on_complete = NULL;
    }

    pool = ctx->pool;
    ctx->pool = NULL;

    if (pool) {
        /* destroys the temporary pool and the reqmng object itself */
        ngx_destroy_pool(pool);
    }
    /* ctx is invalid after this point */
}

/* ================ Common Management ================== */

/*
 * Stream payload (Plus-compatible):
 *   match.send set            -> that buffer
 *   match without send        -> 0 (server speaks first / connect-only)
 *   no match, UDP             -> "nginx health check"
 *   no match, TCP/TLS         -> 0 (connect-only)
 */
static size_t
_reqmng_stream_payload(reqmng_ctx_t *ctx, ngx_uint_t is_udp,
                       char **req_data)
{
    ngx_healthcheck_stream_match_t *m;

    *req_data = NULL;

    if (ctx->hc_stream == NULL) {
        return 0;
    }

    m = ctx->hc_stream->match;
    if (m && m->send.len) {
        *req_data = (char *) m->send.data;
        return m->send.len;
    }
    if (m) {
        return 0;
    }
    if (is_udp) {
        static const char probe[] = "nginx health check";
        *req_data = (char *) probe;
        return sizeof(probe) - 1;
    }
    return 0;
}

static size_t
_reqmng_udp_generate(reqmng_ctx_t *ctx, u_char *data, size_t size)
{
    char   *req_data;
    size_t  req_data_len;

    req_data_len = _reqmng_stream_payload(ctx, 1, &req_data);
    if (req_data && data && size >= req_data_len) {
        (void) ngx_cpymem(data, req_data, req_data_len);
    }
    return req_data_len;
}

static size_t
_reqmng_tcp_generate(reqmng_ctx_t *ctx, u_char *data, size_t size)
{
    char   *req_data;
    size_t  req_data_len;

    req_data_len = _reqmng_stream_payload(ctx, 0, &req_data);
    if (req_data && data && size >= req_data_len) {
        (void) ngx_cpymem(data, req_data, req_data_len);
    }
    return req_data_len;
}

static size_t
_reqmng_http_generate(reqmng_ctx_t *ctx, u_char *data, size_t size)
{
    ngx_str_t host = ctx->host.len ? ctx->host
                                   : (ngx_str_t){ .len = 0, .data = (u_char *)"" };
    ngx_str_t uri  = (ctx->hc_http && ctx->hc_http->uri.len)
                     ? ctx->hc_http->uri
                     : (ngx_str_t)ngx_string("/");
    /* fmt length upper bound: fixed text + uri + host */
    static const char req_fmt[] =
        "GET %V HTTP/1.1\r\n"
        "Host: %V\r\n"
        "User-Agent: nginx-healthcheck\r\n"
        "Connection: close\r\n\r\n";

    if (!size) {
        return sizeof(req_fmt) + uri.len + host.len;
    }

    u_char *end = ngx_slprintf(data, data + size, req_fmt, &uri, &host);
    return (size_t)(end - data);
}

static size_t
_reqmng_grpc_generate(reqmng_ctx_t *ctx, u_char *data, size_t size)
{
    /*
     * Build a minimal valid HTTP/2 request for grpc.health.v1.Health/Check
     * with an empty HealthCheckRequest.
     *
     * Variable parts:
     *   :scheme    = "https" when TLS is used, otherwise "http"
     *   :authority = peer host (prefer host without port, fall back to conn_name)
     *
     * Frame layout:
     *   preface (24) + SETTINGS (9) + HEADERS (9 + hpack) + DATA (9 + 5)
     */

    ngx_str_t authority = ctx->host.len ? ctx->host
                                        : (ctx->conn_name.len ? ctx->conn_name
                                                              : (ngx_str_t)ngx_string("localhost"));
    ngx_str_t scheme    = ctx->ssl ? (ngx_str_t)ngx_string("https")
                                   : (ngx_str_t)ngx_string("http");

    /* Fixed HPACK pieces (literal, no indexing, no Huffman) */
    static const u_char h_method[] = {
        0x00, 0x07, 0x3a, 0x6d, 0x65, 0x74, 0x68, 0x6f, 0x64,  /* :method */
        0x04, 0x50, 0x4f, 0x53, 0x54                             /* POST */
    };
    static const u_char h_path[] = {
        0x00, 0x05, 0x3a, 0x70, 0x61, 0x74, 0x68,                 /* :path */
        0x1c,                                                      /* len=28 */
        '/', 'g', 'r', 'p', 'c', '.', 'h', 'e', 'a', 'l', 't', 'h',
        '.', 'v', '1', '.', 'H', 'e', 'a', 'l', 't', 'h', '/', 'C',
        'h', 'e', 'c', 'k'
    };
    static const u_char h_ctype[] = {
        0x00, 0x0c, 'c', 'o', 'n', 't', 'e', 'n', 't', '-', 't', 'y', 'p', 'e',
        0x10, 'a', 'p', 'p', 'l', 'i', 'c', 'a', 't', 'i', 'o', 'n', '/', 'g', 'r', 'p', 'c'
    };
    static const u_char h_te[] = {
        0x00, 0x02, 't', 'e',
        0x08, 't', 'r', 'a', 'i', 'l', 'e', 'r', 's'
    };

    /* :scheme HPACK header size: 1 + 1+7 + 1 + scheme.len */
    size_t scheme_hpack = 1 + 8 + 1 + scheme.len;          /* 0x00 0x07 :scheme + len + value */
    /* :authority HPACK: 1 + 1+10 + 1 + authority.len */
    size_t auth_hpack   = 1 + 11 + 1 + authority.len;

    size_t hpack_len = sizeof(h_method) + sizeof(h_path)
                     + scheme_hpack + auth_hpack
                     + sizeof(h_ctype) + sizeof(h_te);

    size_t total = 24                          /* preface */
                 + 9                           /* SETTINGS */
                 + 9 + hpack_len               /* HEADERS */
                 + 9 + 5;                      /* DATA (empty msg) */

    if (!data || size < total) {
        return total;
    }

    u_char *p = data;

    /* HTTP/2 connection preface */
    static const u_char preface[25] =
        "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    p = ngx_cpymem(p, preface, 24);

    /* SETTINGS frame, empty */
    *p++ = 0x00; *p++ = 0x00; *p++ = 0x00;     /* length = 0 */
    *p++ = 0x04;                               /* type = SETTINGS */
    *p++ = 0x00;                               /* flags */
    *p++ = 0x00; *p++ = 0x00; *p++ = 0x00; *p++ = 0x00; /* stream = 0 */

    /* HEADERS frame header */
    *p++ = (u_char)((hpack_len >> 16) & 0xff);
    *p++ = (u_char)((hpack_len >>  8) & 0xff);
    *p++ = (u_char)( hpack_len        & 0xff);
    *p++ = 0x01;                               /* type = HEADERS */
    *p++ = 0x04;                               /* flags = END_HEADERS */
    *p++ = 0x00; *p++ = 0x00; *p++ = 0x00; *p++ = 0x01; /* stream = 1 */

    /* HPACK payload */
    p = ngx_cpymem(p, h_method, sizeof(h_method));
    p = ngx_cpymem(p, h_path,   sizeof(h_path));

    /* :scheme */
    *p++ = 0x00;
    *p++ = 0x07;
    p = ngx_cpymem(p, (u_char *)":scheme", 7);
    *p++ = (u_char)scheme.len;
    p = ngx_cpymem(p, scheme.data, scheme.len);

    /* :authority */
    *p++ = 0x00;
    *p++ = 0x0a;
    p = ngx_cpymem(p, (u_char *)":authority", 10);
    *p++ = (u_char)authority.len;
    p = ngx_cpymem(p, authority.data, authority.len);

    p = ngx_cpymem(p, h_ctype, sizeof(h_ctype));
    p = ngx_cpymem(p, h_te,    sizeof(h_te));

    /* DATA frame: empty protobuf HealthCheckRequest, END_STREAM */
    *p++ = 0x00; *p++ = 0x00; *p++ = 0x05;     /* length = 5 */
    *p++ = 0x00;                               /* type = DATA */
    *p++ = 0x01;                               /* flags = END_STREAM */
    *p++ = 0x00; *p++ = 0x00; *p++ = 0x00; *p++ = 0x01; /* stream = 1 */
    *p++ = 0x00;                               /* compressed = 0 */
    *p++ = 0x00; *p++ = 0x00; *p++ = 0x00; *p++ = 0x00; /* msg_len = 0 */

    return (size_t)(p - data);
}

static void
_reqmng_on_complete(reqmng_ctx_t *ctx)
{
    /* zone stopped/recreated: do not touch SHM pointers */
    if (ctx->zone_epoch == 0
        || ctx->zone_epoch_slot == NULL
        || *ctx->zone_epoch_slot != ctx->zone_epoch)
    {
        return;
    }

    if (ctx->u_on_complete) {
        ngx_healthcheck_reqmng_info_t info = {
            .module_type =  ctx->module_type,
            .proto_type  =  ctx->proto_type,
            .conn_name   = &ctx->conn_name,
            .reqmng      =  ctx,
            .result      =  ctx->result,
            .u_data_ctx  = ctx->u_data_ctx,
            .u_data_pool = ctx->u_data_pool,
            .u_data      = ctx->u_data,
        };
        ctx->u_on_complete(&info);
    }
}

static void
_reqmng_udp_tcp_on_complete_check_match(reqmng_ctx_t *ctx)
{
    if (ctx->recv_data) {
        size_t    len  = ctx->recv_data->last - ctx->recv_data->pos;
        ngx_str_t recv = { .len = len, .data = ctx->recv_data->pos };
        ngx_healthcheck_stream_match_t *m = ctx->hc_stream->match;

        for (ngx_uint_t ie = 0; ie < m->expect.nelts; ie++) {
            ngx_str_t   *expect = (ngx_str_t *)m->expect.elts + ie;
            ngx_regex_t *expect_re = *((ngx_regex_t **)m->expect_re.elts + ie);
            ngx_uint_t  *expect_cmp = (ngx_uint_t *)m->expect_cmp.elts + ie;

            if (*expect_cmp == NGX_HEALTHCHECK_CMP_EQ) {
                ctx->result = ngx_healthcheck_strcmp_str(&recv, expect) == 0 ? NGX_OK : NGX_ERROR;

            } else if (*expect_cmp == NGX_HEALTHCHECK_CMP_NE) {
                ctx->result = ngx_healthcheck_strcmp_str(&recv, expect) != 0 ? NGX_OK : NGX_ERROR;

            } else if (*expect_cmp == NGX_HEALTHCHECK_CMP_LK) {
                ctx->result = ngx_regex_exec(expect_re, &recv, NULL, 0) >= 0 ? NGX_OK : NGX_ERROR;

            } else if (*expect_cmp == NGX_HEALTHCHECK_CMP_NL) {
                ctx->result = ngx_regex_exec(expect_re, &recv, NULL, 0) == NGX_REGEX_NO_MATCHED ?
                        NGX_OK : NGX_ERROR;
            }
            if (ctx->result != NGX_OK) {
                break;
            }
        }
    } else {
        ctx->result = NGX_ERROR;
    }
}

static void
_reqmng_udp_on_complete(reqmng_ctx_t *ctx)
{
    if (ctx->result == NGX_OK) {
        if (ctx->hc_stream && ctx->hc_stream->match) {
            _reqmng_udp_tcp_on_complete_check_match(ctx);

        } else if (ctx->hc_stream) {
            /* pure UDP: require a non-empty reply */
            if (ctx->recv_data
                && ctx->recv_data->last > ctx->recv_data->pos)
            {
                ctx->result = NGX_OK;
            } else {
                ctx->result = NGX_ERROR;
            }
        } else {
            ctx->result = NGX_ERROR;
        }

        _reqmng_on_complete(ctx);
    } else {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0, "_reqmng_udp_on_complete:: %V failed, result=%i",
                      &ctx->conn_name, ctx->result);
        _reqmng_on_complete(ctx);
    }
}

static void
_reqmng_tcp_on_complete(reqmng_ctx_t *ctx)
{
    if (ctx->result == NGX_OK) {
        if (ctx->hc_stream && ctx->hc_stream->match) {
            _reqmng_udp_tcp_on_complete_check_match(ctx);

        } else if (ctx->hc_stream) {
            /* pure TCP (no match): successful connect / clean close is enough */
            ctx->result = NGX_OK;
        } else {
            ctx->result = NGX_ERROR;
        }

        _reqmng_on_complete(ctx);
    } else {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0, "_reqmng_tcp_on_complete:: %V failed, result=%i",
                      &ctx->conn_name, ctx->result);
        _reqmng_on_complete(ctx);
    }
}

static ngx_int_t
_reqmng_http_on_complete_check_code(reqmng_ctx_t *ctx, ngx_str_t *version, ngx_str_t *code, ngx_str_t *reason)
{
    ngx_log_debug(NGX_LOG_DEBUG_HTTP, ctx->log, 0,
                  "_reqmng_http_on_complete_check_code:: version: \"%V\", code: \"%V\", reason: \"%V\"",
                  version, code, reason);

    if (!ctx->hc_http || !code || !code->len) {
        ctx->result = NGX_ERROR;
        return ctx->result;
    }
    ngx_int_t code_i = ngx_atoi(code->data, code->len);
    if (code_i < 0) {
        ctx->result = NGX_ERROR;
        return ctx->result;
    }

    if (!ctx->hc_http->match) {
        ctx->result = (code_i >= 200 && code_i < 400) ? NGX_OK : NGX_ERROR;
    } else {
        ngx_array_t *codes_max = &ctx->hc_http->match->stat_codes_max;
        ngx_array_t *codes_min = &ctx->hc_http->match->stat_codes_min;
        ngx_array_t *codes_not = &ctx->hc_http->match->stat_codes_not;
        ngx_uint_t   has_positive = 0;
        ngx_uint_t   matched_positive = 0;
        ngx_uint_t   matched_negative = 0;

        /* Negatives: any match fails. Positives: OR across ranges. */
        for (ngx_uint_t ic = 0; ic < codes_max->nelts; ic++) {
            ngx_uint_t *code_max = (ngx_uint_t *)codes_max->elts + ic;
            ngx_uint_t *code_min = (ngx_uint_t *)codes_min->elts + ic;
            ngx_uint_t *code_not = (ngx_uint_t *)codes_not->elts + ic;
            ngx_uint_t  in_range = ((ngx_uint_t)code_i >= *code_min
                                   && (ngx_uint_t)code_i <= *code_max);

            if (*code_not) {
                if (in_range) {
                    matched_negative = 1;
                }
            } else {
                has_positive = 1;
                if (in_range) {
                    matched_positive = 1;
                }
            }
        }

        if (matched_negative) {
            ctx->result = NGX_ERROR;
        } else if (has_positive) {
            ctx->result = matched_positive ? NGX_OK : NGX_ERROR;
        } else {
            /* only negatives (or none) and none matched -> OK */
            ctx->result = NGX_OK;
        }
    }

    return ctx->result;
}

/* pe_seen marks presence-requiring rules that matched a header line. */
static ngx_int_t
_reqmng_http_on_complete_check_header(reqmng_ctx_t *ctx, ngx_str_t *name,
                                      ngx_str_t *value, ngx_uint_t *pe_seen)
{
    ngx_log_debug(NGX_LOG_DEBUG_HTTP, ctx->log, 0,
                 "_reqmng_http_on_complete_check_header:: header name: \"%V\", header value: \"%V\"",
                  name, value);

    if (!ctx->hc_http || !name || !value || !name->len) {
        ctx->result = NGX_ERROR;
        return ctx->result;
    }
    if (!ctx->hc_http->match) {
        return NGX_OK;
    }

    ngx_array_t *names   = &ctx->hc_http->match->head_names;
    ngx_array_t *vals    = &ctx->hc_http->match->head_vals;
    ngx_array_t *vals_re = &ctx->hc_http->match->head_vals_re;
    ngx_array_t *cmps    = &ctx->hc_http->match->head_cmp;

    for (ngx_uint_t in = 0; in < names->nelts; in++) {
        ngx_str_t   *rname  = (ngx_str_t *)names->elts + in;
        ngx_str_t   *val    = (ngx_str_t *)vals->elts + in;
        ngx_regex_t *val_re = *((ngx_regex_t **)vals_re->elts + in);
        ngx_uint_t  *cmp    = (ngx_uint_t *)cmps->elts + in;

        /* only rules for this header name apply */
        if (ngx_healthcheck_strcmp_str(name, rname) != 0) {
            continue;
        }

        /* PE/=/!=/~/!~ require the header; only NP succeeds if absent */
        if (*cmp != NGX_HEALTHCHECK_CMP_NP && pe_seen) {
            pe_seen[in] = 1;
        }

        if (*cmp == NGX_HEALTHCHECK_CMP_PE) {
            ctx->result = NGX_OK;

        } else if (*cmp == NGX_HEALTHCHECK_CMP_NP) {
            /* not present: header appeared -> fail */
            ctx->result = NGX_ERROR;
            return ctx->result;

        } else if (*cmp == NGX_HEALTHCHECK_CMP_EQ) {
            ctx->result = ngx_healthcheck_strcmp_str(value, val) == 0
                          ? NGX_OK : NGX_ERROR;

        } else if (*cmp == NGX_HEALTHCHECK_CMP_NE) {
            ctx->result = ngx_healthcheck_strcmp_str(value, val) != 0
                          ? NGX_OK : NGX_ERROR;

        } else if (*cmp == NGX_HEALTHCHECK_CMP_LK) {
            if (val_re == NULL) {
                ctx->result = NGX_ERROR;
            } else {
                ctx->result = ngx_regex_exec(val_re, value, NULL, 0) >= 0
                              ? NGX_OK : NGX_ERROR;
            }

        } else if (*cmp == NGX_HEALTHCHECK_CMP_NL) {
            if (val_re == NULL) {
                ctx->result = NGX_ERROR;
            } else {
                ctx->result = ngx_regex_exec(val_re, value, NULL, 0)
                              == NGX_REGEX_NO_MATCHED ? NGX_OK : NGX_ERROR;
            }
        }

        if (ctx->result != NGX_OK) {
            return ctx->result;
        }
    }

    return NGX_OK;
}


/* Fail if any presence-requiring header rule (PE/=/!=/~/!~) was never observed. */
static ngx_int_t
_reqmng_http_on_complete_check_headers_present(reqmng_ctx_t *ctx,
                                               ngx_uint_t *pe_seen)
{
    if (!ctx->hc_http || !ctx->hc_http->match || pe_seen == NULL) {
        return NGX_OK;
    }

    ngx_array_t *cmps = &ctx->hc_http->match->head_cmp;
    ngx_array_t *names = &ctx->hc_http->match->head_names;

    for (ngx_uint_t in = 0; in < cmps->nelts; in++) {
        ngx_uint_t *cmp = (ngx_uint_t *)cmps->elts + in;

        if (*cmp != NGX_HEALTHCHECK_CMP_NP && pe_seen[in] == 0) {
            ngx_str_t *rname = (ngx_str_t *)names->elts + in;
            ngx_log_debug(NGX_LOG_DEBUG_HTTP, ctx->log, 0,
                          "_reqmng_http_on_complete_check_headers_present:: "
                          "required header \"%V\" is missing", rname);
            ctx->result = NGX_ERROR;
            return NGX_ERROR;
        }
    }

    return NGX_OK;
}

static ngx_int_t
_reqmng_http_on_complete_check_body(reqmng_ctx_t *ctx, ngx_str_t *body)
{
    ngx_log_debug(NGX_LOG_DEBUG_HTTP, ctx->log, 0, "_reqmng_http_on_complete_check_body:: \"%V\"", body);

    if (!ctx->hc_http) {
        ctx->result = NGX_ERROR;
        return ctx->result;
    }

    /* no match block, or match without body rules: body is irrelevant */
    if (!ctx->hc_http->match || ctx->hc_http->match->body_vals.nelts == 0) {
        return NGX_OK;
    }

    {
        ngx_array_t *vals    = &ctx->hc_http->match->body_vals;
        ngx_array_t *vals_re = &ctx->hc_http->match->body_vals_re;
        ngx_array_t *cmps    = &ctx->hc_http->match->body_cmp;
        ngx_str_t    empty   = ngx_null_string;
        ngx_str_t   *b       = (body && body->len) ? body : &empty;

        for (ngx_uint_t in = 0; in < vals->nelts; in++) {
            ngx_str_t   *val    = (ngx_str_t *)vals->elts + in;
            ngx_regex_t *val_re = *((ngx_regex_t **)vals_re->elts + in);
            ngx_uint_t  *cmp    = (ngx_uint_t *)cmps->elts + in;

            if (*cmp == NGX_HEALTHCHECK_CMP_EQ) {
                /* empty body cannot equal a non-empty expected value */
                ctx->result = (b->len && ngx_healthcheck_strcmp_str(b, val) == 0)
                              ? NGX_OK : NGX_ERROR;

            } else if (*cmp == NGX_HEALTHCHECK_CMP_NE) {
                /* empty body is not equal to expected -> success */
                ctx->result = (!b->len || ngx_healthcheck_strcmp_str(b, val) != 0)
                              ? NGX_OK : NGX_ERROR;

            } else if (*cmp == NGX_HEALTHCHECK_CMP_LK) {
                if (val_re == NULL || !b->len) {
                    ctx->result = NGX_ERROR;
                } else {
                    ctx->result = ngx_regex_exec(val_re, b, NULL, 0) >= 0
                                  ? NGX_OK : NGX_ERROR;
                }

            } else if (*cmp == NGX_HEALTHCHECK_CMP_NL) {
                /* empty body does not match pattern -> success */
                if (val_re == NULL) {
                    ctx->result = NGX_ERROR;
                } else if (!b->len) {
                    ctx->result = NGX_OK;
                } else {
                    ctx->result = ngx_regex_exec(val_re, b, NULL, 0)
                                  == NGX_REGEX_NO_MATCHED ? NGX_OK : NGX_ERROR;
                }
            }

            if (ctx->result != NGX_OK) {
                return ctx->result;
            }
        }
    }

    return NGX_OK;
}

static void
_reqmng_http_on_complete(reqmng_ctx_t *ctx)
{
    ngx_buf_t  *buf = ctx->recv_data;
    ngx_uint_t *pe_seen = NULL;
    ngx_uint_t  nheaders = 0;

    if (ctx->result == NGX_OK) {
        /* pe_seen tracks presence-requiring header rules that were observed */
        if (ctx->hc_http && ctx->hc_http->match
            && ctx->hc_http->match->head_cmp.nelts > 0)
        {
            nheaders = ctx->hc_http->match->head_cmp.nelts;
            pe_seen = ngx_pcalloc(ctx->pool, nheaders * sizeof(ngx_uint_t));
            /* alloc fail: skip PE tracking for this probe */
        }

        ngx_uint_t iline = 0;
        u_char *pos = buf->pos;
        u_char *tok = NULL;
        for (; (tok = ngx_strlcasestrn(pos, buf->last, (u_char *)"\r\n", 2 - 1)); iline++) {
            ngx_str_t line = { .len = tok - pos, .data = pos };
            pos = tok + 2;

            if ((iline == 0) && line.len) {
                int caps[12];
                ngx_int_t rc = ngx_regex_exec(ctx->hc_http->regex_h1_status, &line, caps, 12);
                if (rc == 4) {
                    ngx_str_t version = { .data = line.data + caps[2], .len = (size_t)(caps[3] - caps[2]) };
                    ngx_str_t code =    { .data = line.data + caps[4], .len = (size_t)(caps[5] - caps[4]) };
                    ngx_str_t reason =  { .data = line.data + caps[6], .len = (size_t)(caps[7] - caps[6]) };
                    if (_reqmng_http_on_complete_check_code(ctx, &version, &code, &reason) != NGX_OK) {
                        break;
                    }
                } else {
                    tok = NULL;
                    break;
                }
            } else if (line.len) {
                int caps[9];
                ngx_int_t rc = ngx_regex_exec(ctx->hc_http->regex_h1_header, &line, caps, 9);

                if (rc == 3) {
                    ngx_str_t name  = { .data = line.data + caps[2], .len = (size_t)(caps[3] - caps[2]) };
                    ngx_str_t value = { .data = line.data + caps[4], .len = (size_t)(caps[5] - caps[4]) };
                    if (_reqmng_http_on_complete_check_header(ctx, &name, &value, pe_seen) != NGX_OK) {
                        break;
                    }
                } else {
                    tok = NULL;
                    break;
                }
            } else {
                /* empty line: end of headers, verify PE rules */
                if (_reqmng_http_on_complete_check_headers_present(ctx, pe_seen) != NGX_OK) {
                    break;
                }
                ngx_str_t body = { .len = buf->last - pos, .data = pos };
                if (_reqmng_http_on_complete_check_body(ctx, &body) != NGX_OK) {
                    break;
                }
                break;
            }
        }
        if (!tok) {
            size_t len = buf->last - buf->pos;
            ngx_log_debug(NGX_LOG_DEBUG_HTTP, ctx->log, 0,
                          "_reqmng_http_on_complete:: unexpected HTTP response from \"%V\": \"%*s\"",
                          &ctx->conn_name, len, buf->pos);
            ctx->result = NGX_ERROR;
        }
        _reqmng_on_complete(ctx);
    } else {
        ngx_log_debug(NGX_LOG_DEBUG_HTTP, ctx->log, 0, "_reqmng_http_on_complete:: %V failed, result=%i",
                      &ctx->conn_name, ctx->result);
        _reqmng_on_complete(ctx);
    }
}

#define NGX_HC_H2_DATA           0x0
#define NGX_HC_H2_HEADERS        0x1
#define NGX_HC_H2_SETTINGS       0x4
#define NGX_HC_H2_PING           0x6
#define NGX_HC_H2_GOAWAY         0x7
#define NGX_HC_H2_WINDOW_UPDATE  0x8

#define NGX_HC_GRPC_SERVING      1

static const u_char *
_reqmng_grpc_read_varint(const u_char *p, const u_char *end, uint64_t *out)
{
    uint64_t    v = 0;
    ngx_uint_t  shift = 0;

    while (p < end && shift < 64) {
        u_char b = *p++;

        v |= (uint64_t) (b & 0x7f) << shift;
        if ((b & 0x80) == 0) {
            *out = v;
            return p;
        }
        shift += 7;
    }

    return NULL;
}


static ngx_int_t
_reqmng_grpc_parse_serving(const u_char *msg, size_t msg_len, ngx_int_t *serving)
{
    const u_char *p = msg;
    const u_char *end = msg + msg_len;

    while (p < end) {
        uint64_t    key, val, flen;
        ngx_uint_t  field, wire;

        p = _reqmng_grpc_read_varint(p, end, &key);
        if (p == NULL) {
            return NGX_ERROR;
        }

        field = (ngx_uint_t) (key >> 3);
        wire  = (ngx_uint_t) (key & 0x7);

        if (wire == 0) {
            p = _reqmng_grpc_read_varint(p, end, &val);
            if (p == NULL) {
                return NGX_ERROR;
            }
            if (field == 1) {
                *serving = (ngx_int_t) val;
                return NGX_OK;
            }

        } else if (wire == 2) {
            p = _reqmng_grpc_read_varint(p, end, &flen);
            if (p == NULL || (size_t) (end - p) < flen) {
                return NGX_ERROR;
            }
            p += flen;

        } else if (wire == 5) {
            if ((size_t) (end - p) < 4) {
                return NGX_ERROR;
            }
            p += 4;

        } else if (wire == 1) {
            if ((size_t) (end - p) < 8) {
                return NGX_ERROR;
            }
            p += 8;

        } else {
            return NGX_ERROR;
        }
    }

    return NGX_ERROR;
}


/* -1 not found, 1 = grpc-status 0, 0 = non-zero status */
static ngx_int_t
_reqmng_grpc_scan_trailers(const u_char *payload, size_t len)
{
    static const u_char key[] = "grpc-status";
    const u_char       *found, *q, *end;
    size_t              i, klen = sizeof(key) - 1;
    ngx_int_t           code;

    if (len < klen + 1) {
        return -1;
    }

    found = NULL;
    for (i = 0; i + klen <= len; i++) {
        if (ngx_memcmp(payload + i, key, klen) == 0) {
            found = payload + i + klen;
            break;
        }
    }
    if (found == NULL) {
        return -1;
    }

    end = payload + len;
    q = found;
    while (q < end && q < found + 6) {
        if (*q >= '0' && *q <= '9') {
            code = 0;
            while (q < end && *q >= '0' && *q <= '9' && code < 1000) {
                code = code * 10 + (*q - '0');
                q++;
            }
            return (code == 0) ? 1 : 0;
        }
        q++;
    }

    return -1;
}


static void
_reqmng_grpc_on_complete(reqmng_ctx_t *ctx)
{
    size_t     len, off;
    u_char    *buf;
    ngx_int_t  serving, trailer_ok;
    uint32_t   flen, sid;
    u_char     ftype;

    if (ctx->result != NGX_OK) {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0,
                      "_reqmng_grpc_on_complete:: %V failed, result=%i",
                      &ctx->conn_name, ctx->result);
        _reqmng_on_complete(ctx);
        return;
    }

    if (ctx->recv_data == NULL
        || ctx->recv_data->last <= ctx->recv_data->pos)
    {
        ctx->result = NGX_ERROR;
        _reqmng_on_complete(ctx);
        return;
    }

    buf = ctx->recv_data->pos;
    len = (size_t) (ctx->recv_data->last - ctx->recv_data->pos);
    off = 0;
    serving = -1;
    trailer_ok = -1;

    if (len >= 24
        && ngx_memcmp(buf, "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n", 24) == 0)
    {
        off = 24;
    }

    while (off + 9 <= len) {
        flen = ((uint32_t) buf[off] << 16)
             | ((uint32_t) buf[off + 1] << 8)
             |  (uint32_t) buf[off + 2];
        ftype = buf[off + 3];
        sid   = ((uint32_t) buf[off + 5] << 24)
              | ((uint32_t) buf[off + 6] << 16)
              | ((uint32_t) buf[off + 7] << 8)
              |  (uint32_t) buf[off + 8];
        sid &= 0x7fffffff;

        off += 9;

        if (flen > 16384 || off + flen > len) {
            break;
        }

        if (ftype == NGX_HC_H2_SETTINGS
            || ftype == NGX_HC_H2_WINDOW_UPDATE
            || ftype == NGX_HC_H2_PING
            || ftype == NGX_HC_H2_GOAWAY)
        {
            off += flen;
            continue;
        }

        if (ftype == NGX_HC_H2_DATA && sid == 1 && serving < 0) {
            const u_char *p = buf + off;
            uint32_t      msg_len;

            if (flen >= 5 && p[0] == 0x00) {
                msg_len = ((uint32_t) p[1] << 24)
                        | ((uint32_t) p[2] << 16)
                        | ((uint32_t) p[3] << 8)
                        |  (uint32_t) p[4];
                if (5 + msg_len <= flen) {
                    (void) _reqmng_grpc_parse_serving(p + 5, msg_len, &serving);
                }
            }
            off += flen;
            continue;
        }

        if (ftype == NGX_HC_H2_HEADERS && sid == 1 && trailer_ok < 0) {
            trailer_ok = _reqmng_grpc_scan_trailers(buf + off, flen);
            off += flen;
            continue;
        }

        off += flen;
    }

    ngx_log_debug(NGX_LOG_DEBUG_HTTP, ctx->log, 0,
                  "_reqmng_grpc_on_complete:: serving=%i trailer_ok=%i from %V",
                  serving, trailer_ok, &ctx->conn_name);

    /* UP only when status == SERVING; non-zero grpc-status trailer => DOWN */
    if (serving == NGX_HC_GRPC_SERVING && trailer_ok != 0) {
        ctx->result = NGX_OK;
    } else {
        ctx->result = NGX_ERROR;
    }

    _reqmng_on_complete(ctx);
}

ngx_int_t
ngx_healthcheck_reqmng_sent(ngx_healthcheck_reqmng_t **reqmng,
                            ngx_healthcheck_reqmng_request_t *request)
{
    ngx_pool_t                 *pool;
    ngx_healthcheck_reqmng_t   *ctx;
    u_char                      buf[NGX_SOCKADDR_STRLEN];
    ngx_uint_t                  len;
    size_t                      send_size;

    *reqmng = NULL;

    /*
     * Entire probe state (ctx + buffers + conn_name) lives in one temporary
     * pool.  _req_finalize() destroys the pool and therefore the ctx itself -
     * no leak into cycle->pool.
     */
    pool = ngx_create_pool(REQ_DATA_INIT_SIZE * 2, request->cycle->log);
    if (pool == NULL) {
        ngx_log_error(NGX_LOG_ERR, request->cycle->log, 0,
                      "ngx_healthcheck_reqmng_sent: can't create connection memory pool");
        return NGX_ERROR;
    }

    ctx = ngx_pcalloc(pool, sizeof(ngx_healthcheck_reqmng_t));
    if (ctx == NULL) {
        ngx_destroy_pool(pool);
        ngx_log_error(NGX_LOG_EMERG, request->cycle->log, 0,
                      "ngx_healthcheck_reqmng_sent: ngx_pcalloc allocation failed");
        return NGX_ERROR;
    }

    *reqmng = ctx;

    ctx->pool          = pool;
    ctx->module_type   = request->module_type;
    ctx->log           = request->cycle->log;
    ctx->ssl           = request->ssl;
    ctx->u_on_complete = request->on_complete;
    ctx->u_data_ctx    = request->u_data_ctx;
    ctx->u_data_pool   = request->u_data_pool;
    ctx->u_data        = request->u_data;
    ctx->zone_epoch      = request->zone_epoch;
    ctx->zone_epoch_slot = request->zone_epoch_slot;
    ctx->finalized     = 0;
    ctx->in_queue      = 0;

    if (!ngx_hc_active_probes_init) {
        ngx_queue_init(&ngx_hc_active_probes);
        ngx_hc_active_probes_init = 1;
    }
    ngx_queue_insert_tail(&ngx_hc_active_probes, &ctx->link);
    ctx->in_queue = 1;

    ngx_memcpy(&ctx->sockaddr, request->sockaddr, request->socklen);
    ctx->socklen = request->socklen;

    if (ctx->module_type == NGX_HTTP_MODULE) {
        if (request->hc_http == NULL) {
            goto failed;
        }
        ctx->proto_type = request->hc_http->type;
        ctx->hc_http    = request->hc_http;

    } else if (ctx->module_type == NGX_STREAM_MODULE) {
        if (request->hc_stream == NULL) {
            goto failed;
        }
        ctx->proto_type = request->hc_stream->type;
        ctx->hc_stream  = request->hc_stream;

    } else {
        goto failed;
    }

    /* timeout= applies to connect, write and read (default 5s) */
    {
        ngx_msec_t  t = 5000;

        if (ctx->hc_http && ctx->hc_http->timeout) {
            t = ctx->hc_http->timeout;
        } else if (ctx->hc_stream && ctx->hc_stream->timeout) {
            t = ctx->hc_stream->timeout;
        }
        ctx->tmout_conn = ctx->tmout_write = ctx->tmout_read = t;
    }

    /*
     * If health_check has an explicit port=N, override the peer address port
     * used for the probe connection.  The SHM peer key still uses the
     * upstream peer port; only the outbound check socket is redirected.
     */
    {
        ngx_uint_t  port = NGX_CONF_UNSET_UINT;

        if (ctx->hc_http && ctx->hc_http->port != NGX_CONF_UNSET_UINT) {
            port = ctx->hc_http->port;
        } else if (ctx->hc_stream && ctx->hc_stream->port != NGX_CONF_UNSET_UINT) {
            port = ctx->hc_stream->port;
        }

        if (port != NGX_CONF_UNSET_UINT) {
            ngx_inet_set_port((struct sockaddr *) &ctx->sockaddr,
                              (in_port_t) port);
        }
    }

    /* conn_name = "IP:port" (logging, some protocol fields) */
    len = ngx_sock_ntop((struct sockaddr *) &ctx->sockaddr, ctx->socklen,
                        buf, sizeof(buf), 1);
    if (len) {
        ctx->conn_name.data = ngx_pnalloc(pool, len);
        if (ctx->conn_name.data == NULL) {
            goto failed;
        }
        ngx_memcpy(ctx->conn_name.data, buf, len);
        ctx->conn_name.len = len;
    }

    /* host = address without port (Host header, SNI, :authority preferred) */
    len = ngx_sock_ntop((struct sockaddr *) &ctx->sockaddr, ctx->socklen,
                        buf, sizeof(buf), 0);
    if (len) {
        ctx->host.data = ngx_pcalloc(pool, len + 1); /* pass 0-term string to openssl */
        if (ctx->host.data == NULL) {
            goto failed;
        }
        ngx_memcpy(ctx->host.data, buf, len);
        ctx->host.len = len;
    }

    switch (ctx->proto_type) {
    case NGX_HEALTHCHECK_PROTO_UDP:
        if (!(ctx->module_type == NGX_STREAM_MODULE && ctx->hc_stream)) {
            goto failed;
        }
        ctx->ssl           = NULL;
        ctx->req_generator = _reqmng_udp_generate;
        ctx->on_complete   = _reqmng_udp_on_complete;
        break;

    case NGX_HEALTHCHECK_PROTO_TCP:
    case NGX_HEALTHCHECK_PROTO_TLS:
        if (!(ctx->module_type == NGX_STREAM_MODULE && ctx->hc_stream)) {
            goto failed;
        }
        ctx->ssl = (ctx->proto_type == NGX_HEALTHCHECK_PROTO_TCP) ? NULL : ctx->ssl;
        ctx->proto_type    = NGX_HEALTHCHECK_PROTO_TCP;
        ctx->req_generator = _reqmng_tcp_generate;
        ctx->on_complete   = _reqmng_tcp_on_complete;
        break;

    case NGX_HEALTHCHECK_PROTO_HTTP:
    case NGX_HEALTHCHECK_PROTO_HTTPS:
        if (!(ctx->module_type == NGX_HTTP_MODULE && ctx->hc_http)) {
            goto failed;
        }
        ctx->ssl = (ctx->proto_type == NGX_HEALTHCHECK_PROTO_HTTP) ? NULL : ctx->ssl;
        ctx->proto_type    = NGX_HEALTHCHECK_PROTO_HTTP;
        ctx->req_generator = _reqmng_http_generate;
        ctx->on_complete   = _reqmng_http_on_complete;
        break;

    case NGX_HEALTHCHECK_PROTO_GRPC:
    case NGX_HEALTHCHECK_PROTO_GRPCS:
        if (!(ctx->module_type == NGX_HTTP_MODULE && ctx->hc_http)) {
            goto failed;
        }
        ctx->ssl = (ctx->proto_type == NGX_HEALTHCHECK_PROTO_GRPC) ? NULL : ctx->ssl;
        ctx->proto_type    = NGX_HEALTHCHECK_PROTO_GRPC;
        ctx->req_generator = _reqmng_grpc_generate;
        ctx->on_complete   = _reqmng_grpc_on_complete;
        break;

    default:
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0,
                      "ngx_healthcheck_reqmng_sent: unexpected protocol type");
        goto failed;
    }

    send_size = ctx->req_generator(ctx, NULL, 0);
    /* send_size == 0 is valid for TCP connect-only and for match without send */
    if (send_size == 0) {
        ngx_healthcheck_stream_match_t *m;
        ngx_uint_t                      empty_ok = 0;

        m = (ctx->hc_stream) ? ctx->hc_stream->match : NULL;
        if (ctx->proto_type == NGX_HEALTHCHECK_PROTO_TCP
            && (m == NULL || m->send.len == 0))
        {
            empty_ok = 1;
        } else if (m && m->send.len == 0) {
            empty_ok = 1;   /* UDP expect-first */
        }
        if (!empty_ok) {
            ngx_log_error(NGX_LOG_ERR, ctx->log, 0,
                          "ngx_healthcheck_reqmng_sent: can't generate request");
            goto failed;
        }
    }

    if (send_size > 0) {
        ctx->send_data = ngx_create_temp_buf(pool, send_size);
        if (ctx->send_data == NULL) {
            ngx_log_error(NGX_LOG_ERR, ctx->log, 0,
                          "ngx_healthcheck_reqmng_sent: can't create temporary buffer");
            goto failed;
        }
        ctx->send_data->last = ctx->send_data->pos
                             + ctx->req_generator(ctx, ctx->send_data->pos, send_size);
    } else {
        /* empty buffer so _req_on_write sees size == 0 */
        ctx->send_data = ngx_create_temp_buf(pool, 1);
        if (ctx->send_data == NULL) {
            ngx_log_error(NGX_LOG_ERR, ctx->log, 0,
                          "ngx_healthcheck_reqmng_sent: can't create temporary buffer");
            goto failed;
        }
        /* pos == last → size 0 */
    }

    if (_req_start(ctx) != NGX_OK) {
        /* _req_start already finalized ctx on failure */
        *reqmng = NULL;
        return NGX_ERROR;
    }

    return NGX_OK;

failed:
    _req_finalize(ctx, NGX_ERROR);
    *reqmng = NULL;   /* ctx was destroyed with the pool */
    return NGX_ERROR;
}


void
ngx_healthcheck_reqmng_cancel_all(ngx_uint_t *epoch_slot)
{
    ngx_queue_t    *q, *next;
    reqmng_ctx_t   *ctx;

    if (!ngx_hc_active_probes_init) {
        return;
    }

    for (q = ngx_queue_head(&ngx_hc_active_probes);
         q != ngx_queue_sentinel(&ngx_hc_active_probes);
         q = next)
    {
        next = ngx_queue_next(q);
        ctx = ngx_queue_data(q, reqmng_ctx_t, link);

        if (epoch_slot && ctx->zone_epoch_slot != epoch_slot) {
            continue;
        }

        _req_finalize(ctx, NGX_ERROR);
    }
}

