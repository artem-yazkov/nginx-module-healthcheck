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
    ngx_msec_t                            rt_start;
    unsigned                              rt_armed:1;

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

    /* HTTP keepalive (used only when hc_http->keepalive_time > 0) */
    ngx_pool_t                           *conn_pool;    /* owns ngx_connection / SSL */
    ngx_msec_t                            ka_born;
    unsigned                              http_msg_ready:1;
    unsigned                              http_chunked:1;
    unsigned                              http_peer_close:1;
    unsigned                              http_has_cl:1;
    unsigned                              http_leftover:1;
    unsigned                              ka_reused:1;
    unsigned                              ka_retried:1;
    off_t                                 http_cl;
};

static ngx_queue_t  ngx_hc_active_probes;
static ngx_uint_t   ngx_hc_active_probes_init = 0;

typedef struct ngx_hc_ka_conn_s {
    ngx_queue_t              queue;
    ngx_pool_t              *pool;
    ngx_connection_t        *c;
    struct sockaddr_storage  sa;
    socklen_t                socklen;
    ngx_str_t                host;
    ngx_uint_t               hc_id;
    unsigned                 ssl:1;
    ngx_msec_t               born;
    ngx_msec_t               keepalive_time;
    ngx_uint_t               zone_epoch;
    ngx_uint_t              *zone_epoch_slot;
    ngx_event_t              idle_ev;
} ngx_hc_ka_conn_t;

static ngx_queue_t  ngx_hc_ka_cache;
static ngx_uint_t   ngx_hc_ka_cache_init = 0;

static void ngx_hc_ka_drop(ngx_hc_ka_conn_t *ka);
static void ngx_hc_ka_flush(ngx_uint_t *epoch_slot);

#define REQ_DATA_INIT_SIZE    1024
#define REQ_DATA_MAX_SIZE    ( 256 * 1024)

static ngx_int_t _req_start (reqmng_ctx_t *ctx);

static ngx_int_t _req_ssl_init(reqmng_ctx_t *ctx);
static void      _req_ssl_handshake_on_complete(ngx_connection_t *c);

static void      _req_on_write (ngx_event_t  *wev);
static void      _req_on_read  (ngx_event_t  *rev);
static ngx_int_t _req_rd_resize(reqmng_ctx_t *ctx);
static void      _req_finalize (reqmng_ctx_t *ctx, ngx_int_t rc);
static void      _req_empty_handler(ngx_event_t *ev);

static ngx_uint_t
_req_http_ka_enabled(reqmng_ctx_t *ctx)
{
    return (ctx->proto_type == NGX_HEALTHCHECK_PROTO_HTTP
            && ctx->hc_http
            && ctx->hc_http->keepalive_time > 0);
}

static void
_req_ka_cache_init(void)
{
    if (!ngx_hc_ka_cache_init) {
        ngx_queue_init(&ngx_hc_ka_cache);
        ngx_hc_ka_cache_init = 1;
    }
}

static void
_req_ka_idle_timer(ngx_event_t *ev)
{
    ngx_hc_ka_conn_t *ka = ev->data;

    if (ka) {
        ngx_hc_ka_drop(ka);
    }
}

static void
_req_ka_idle_read(ngx_event_t *rev)
{
    ngx_connection_t *c = rev->data;
    ngx_hc_ka_conn_t *ka;
    u_char            buf[16];

    if (c == NULL || c->data == NULL) {
        return;
    }
    ka = c->data;

    if (rev->timedout || c->error || rev->error) {
        ngx_hc_ka_drop(ka);
        return;
    }

    (void) c->recv(c, buf, sizeof(buf));
    ngx_hc_ka_drop(ka);
}

static void
ngx_hc_ka_drop(ngx_hc_ka_conn_t *ka)
{
    ngx_connection_t *c;
    ngx_pool_t       *pool;

    if (ka == NULL) {
        return;
    }

    if (ka->idle_ev.timer_set) {
        ngx_del_timer(&ka->idle_ev);
    }

    if (ka->queue.prev && ka->queue.next) {
        ngx_queue_remove(&ka->queue);
        ka->queue.prev = ka->queue.next = NULL;
    }

    c = ka->c;
    ka->c = NULL;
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
    }

    pool = ka->pool;
    ka->pool = NULL;
    if (pool) {
        ngx_destroy_pool(pool);
    }
}

static void
ngx_hc_ka_flush(ngx_uint_t *epoch_slot)
{
    ngx_queue_t      *q, *next;
    ngx_hc_ka_conn_t *ka;

    if (!ngx_hc_ka_cache_init) {
        return;
    }

    for (q = ngx_queue_head(&ngx_hc_ka_cache);
         q != ngx_queue_sentinel(&ngx_hc_ka_cache);
         q = next)
    {
        next = ngx_queue_next(q);
        ka = ngx_queue_data(q, ngx_hc_ka_conn_t, queue);

        if (epoch_slot && ka->zone_epoch_slot != epoch_slot) {
            continue;
        }
        ngx_hc_ka_drop(ka);
    }
}

static ngx_int_t
_req_ka_park(reqmng_ctx_t *ctx)
{
    ngx_connection_t *c;
    ngx_pool_t       *pool;
    ngx_hc_ka_conn_t *ka;
    ngx_msec_t        now, remain;
    u_char           *p;

    c = ctx->conn.connection;
    pool = ctx->conn_pool;
    if (c == NULL || pool == NULL || ctx->hc_http == NULL) {
        return NGX_ERROR;
    }

    now = ngx_current_msec;
    if (now < ctx->ka_born
        || now - ctx->ka_born >= ctx->hc_http->keepalive_time)
    {
        return NGX_ERROR;
    }
    remain = ctx->hc_http->keepalive_time - (now - ctx->ka_born);
    if (remain == 0) {
        return NGX_ERROR;
    }

    _req_ka_cache_init();

    ka = ngx_pcalloc(pool, sizeof(ngx_hc_ka_conn_t));
    if (ka == NULL) {
        return NGX_ERROR;
    }

    ka->pool = pool;
    ka->c = c;
    ka->socklen = ctx->socklen;
    ngx_memcpy(&ka->sa, &ctx->sockaddr, ctx->socklen);
    ka->ssl = ctx->ssl ? 1 : 0;
    ka->hc_id = ctx->hc_http->hc_id;
    ka->born = ctx->ka_born;
    ka->keepalive_time = ctx->hc_http->keepalive_time;
    ka->zone_epoch = ctx->zone_epoch;
    ka->zone_epoch_slot = ctx->zone_epoch_slot;

    if (ctx->host.len) {
        p = ngx_pnalloc(pool, ctx->host.len + 1);
        if (p == NULL) {
            return NGX_ERROR;
        }
        ngx_memcpy(p, ctx->host.data, ctx->host.len);
        p[ctx->host.len] = '\0';
        ka->host.data = p;
        ka->host.len = ctx->host.len;
    }

    ka->idle_ev.handler = _req_ka_idle_timer;
    ka->idle_ev.data = ka;
    ka->idle_ev.log = c->log ? c->log : ctx->log;
    ngx_add_timer(&ka->idle_ev, remain);

    c->data = ka;
    c->pool = pool;
    if (c->read) {
        c->read->handler = _req_ka_idle_read;
        if (c->read->timer_set) {
            ngx_del_timer(c->read);
        }
        if (ngx_handle_read_event(c->read, 0) != NGX_OK) {
            if (ka->idle_ev.timer_set) {
                ngx_del_timer(&ka->idle_ev);
            }
            ka->c = NULL;
            return NGX_ERROR;
        }
    }
    if (c->write) {
        c->write->handler = _req_empty_handler;
        if (c->write->timer_set) {
            ngx_del_timer(c->write);
        }
    }

    ngx_queue_insert_tail(&ngx_hc_ka_cache, &ka->queue);

    ctx->conn_pool = NULL;
    ctx->conn.connection = NULL;
    return NGX_OK;
}

static ngx_connection_t *
ngx_hc_ka_take(reqmng_ctx_t *ctx)
{
    ngx_queue_t      *q, *next;
    ngx_hc_ka_conn_t *ka;
    ngx_connection_t *c;
    ngx_msec_t        now;
    ngx_uint_t        want_ssl;

    if (!ngx_hc_ka_cache_init || !_req_http_ka_enabled(ctx)) {
        return NULL;
    }

    now = ngx_current_msec;
    want_ssl = ctx->ssl ? 1 : 0;

    for (q = ngx_queue_head(&ngx_hc_ka_cache);
         q != ngx_queue_sentinel(&ngx_hc_ka_cache);
         q = next)
    {
        next = ngx_queue_next(q);
        ka = ngx_queue_data(q, ngx_hc_ka_conn_t, queue);

        if (ka->zone_epoch_slot != NULL
            && ka->zone_epoch != 0
            && *ka->zone_epoch_slot != ka->zone_epoch)
        {
            ngx_hc_ka_drop(ka);
            continue;
        }

        if (now < ka->born
            || now - ka->born >= ka->keepalive_time
            || now - ka->born >= ctx->hc_http->keepalive_time)
        {
            ngx_hc_ka_drop(ka);
            continue;
        }

        if (ka->socklen != ctx->socklen
            || ngx_memcmp(&ka->sa, &ctx->sockaddr, ctx->socklen) != 0
            || ka->ssl != want_ssl
            || ka->hc_id != ctx->hc_http->hc_id)
        {
            continue;
        }

        if (ka->host.len != ctx->host.len
            || (ka->host.len
                && ngx_memcmp(ka->host.data, ctx->host.data, ka->host.len) != 0))
        {
            continue;
        }

        c = ka->c;
        if (c == NULL || c->fd == (ngx_socket_t) -1 || c->error || c->close) {
            ngx_hc_ka_drop(ka);
            continue;
        }

        if (ka->idle_ev.timer_set) {
            ngx_del_timer(&ka->idle_ev);
        }
        ngx_queue_remove(&ka->queue);
        ka->queue.prev = ka->queue.next = NULL;
        ka->c = NULL;

        ctx->conn_pool = ka->pool;
        ka->pool = NULL;
        ctx->ka_born = ka->born;
        ctx->ka_reused = 1;
        return c;
    }

    return NULL;
}

static ngx_int_t
_req_ka_reuse(reqmng_ctx_t *ctx)
{
    ngx_connection_t *c;

    c = ngx_hc_ka_take(ctx);
    if (c == NULL) {
        return NGX_DECLINED;
    }

    ngx_memzero(&ctx->conn, sizeof(ctx->conn));
    ctx->conn.sockaddr = (struct sockaddr *) &ctx->sockaddr;
    ctx->conn.socklen = ctx->socklen;
    ctx->conn.name = &ctx->conn_name;
    ctx->conn.log = ctx->log;
    ctx->conn.connection = c;

    c->data = ctx;
    if (c->write) {
        c->write->handler = _req_on_write;
    }
    if (c->read) {
        c->read->handler = _req_on_read;
    }

    ctx->recv_data = NULL;
    ctx->http_msg_ready = 0;
    ctx->http_chunked = 0;
    ctx->http_peer_close = 0;
    ctx->http_has_cl = 0;
    ctx->http_leftover = 0;
    ctx->result = NGX_EAGAIN;

    if (ctx->send_data) {
        ctx->send_data->pos = ctx->send_data->start;
    }

    if (c->write) {
        ngx_add_timer(c->write, ctx->tmout_write);
    }
    if (c->read) {
        ngx_add_timer(c->read, ctx->tmout_read);
    }

    if (c->write) {
        _req_on_write(c->write);
    }
    return NGX_OK;
}

static ngx_int_t
_req_ka_try_retry(reqmng_ctx_t *ctx)
{
    ngx_connection_t *c;

    if (ctx == NULL || ctx->finalized
        || !ctx->ka_reused || ctx->ka_retried)
    {
        return NGX_DECLINED;
    }

    if (ctx->recv_data
        && ctx->recv_data->last > ctx->recv_data->pos)
    {
        return NGX_DECLINED;
    }

    ctx->ka_retried = 1;
    ctx->ka_reused = 0;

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

    if (ctx->conn_pool) {
        ngx_destroy_pool(ctx->conn_pool);
        ctx->conn_pool = NULL;
    }

    ctx->ka_born = 0;
    ctx->recv_data = NULL;
    ctx->http_msg_ready = 0;
    ctx->http_chunked = 0;
    ctx->http_peer_close = 0;
    ctx->http_has_cl = 0;
    ctx->http_leftover = 0;
    ctx->result = NGX_EAGAIN;

    if (ctx->send_data) {
        ctx->send_data->pos = ctx->send_data->start;
    }

    ngx_log_debug(NGX_LOG_DEBUG_HTTP, ctx->log, 0,
                  "_req_ka_try_retry:: reused conn dead, reconnect %V",
                  &ctx->conn_name);

    return _req_start(ctx);
}

static ngx_int_t
_req_http_try_complete(reqmng_ctx_t *ctx)
{
    u_char      *p, *last, *hdr_end, *line, *eol, *colon;
    ngx_int_t    cl;
    size_t       body_got, nlen, vlen;

    if (ctx->recv_data == NULL) {
        return NGX_AGAIN;
    }

    p = ctx->recv_data->pos;
    last = ctx->recv_data->last;
    if (last < p + 4) {
        return NGX_AGAIN;
    }

    hdr_end = NULL;
    for (line = p; line + 3 < last; line++) {
        if (line[0] == '\r' && line[1] == '\n'
            && line[2] == '\r' && line[3] == '\n')
        {
            hdr_end = line + 4;
            break;
        }
    }
    if (hdr_end == NULL) {
        return NGX_AGAIN;
    }

    ctx->http_chunked = 0;
    ctx->http_peer_close = 0;
    ctx->http_has_cl = 0;
    ctx->http_cl = 0;

    line = p;
    eol = ngx_strlchr(line, hdr_end, '\n');
    if (eol == NULL) {
        return NGX_AGAIN;
    }
    if (eol - line >= 8 && ngx_strncmp(line, (u_char *) "HTTP/1.0", 8) == 0) {
        ctx->http_peer_close = 1;
    }

    line = eol + 1;
    while (line + 1 < hdr_end) {
        if (line[0] == '\r' && line[1] == '\n') {
            break;
        }
        eol = ngx_strlchr(line, hdr_end, '\n');
        if (eol == NULL) {
            break;
        }
        colon = ngx_strlchr(line, eol, ':');
        if (colon) {
            nlen = (size_t) (colon - line);
            while (nlen && (line[nlen - 1] == ' ' || line[nlen - 1] == '\t')) {
                nlen--;
            }
            colon++;
            while (colon < eol && (*colon == ' ' || *colon == '\t')) {
                colon++;
            }
            vlen = (size_t) (eol - colon);
            if (vlen && colon[vlen - 1] == '\r') {
                vlen--;
            }

            if (nlen == 14
                && ngx_strncasecmp(line, (u_char *) "Content-Length", 14) == 0)
            {
                cl = ngx_atoi(colon, vlen);
                if (cl == NGX_ERROR || cl < 0) {
                    return NGX_ERROR;
                }
                ctx->http_has_cl = 1;
                ctx->http_cl = cl;
            } else if (nlen == 17
                       && ngx_strncasecmp(line,
                                          (u_char *) "Transfer-Encoding",
                                          17) == 0)
            {
                if (ngx_strlcasestrn(colon, colon + vlen,
                                    (u_char *) "chunked", 6) != NULL)
                {
                    ctx->http_chunked = 1;
                }
            } else if (nlen == 10
                       && ngx_strncasecmp(line, (u_char *) "Connection", 10)
                          == 0)
            {
                if (ngx_strlcasestrn(colon, colon + vlen,
                                    (u_char *) "close", 4) != NULL)
                {
                    ctx->http_peer_close = 1;
                }
            }
        }
        line = eol + 1;
    }

    if (ctx->http_chunked || !ctx->http_has_cl) {
        return NGX_AGAIN;
    }

    body_got = (size_t) (last - hdr_end);
    if (body_got < (size_t) ctx->http_cl) {
        return NGX_AGAIN;
    }
    if (body_got > (size_t) ctx->http_cl) {
        ctx->http_leftover = 1;
        ctx->recv_data->last = hdr_end + (size_t) ctx->http_cl;
    }
    ctx->http_msg_ready = 1;
    return NGX_OK;
}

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
    if (_req_http_ka_enabled(ctx)) {
        ctx->conn_pool = ngx_create_pool(1024, ctx->log);
        if (ctx->conn_pool == NULL) {
            _req_finalize(ctx, NGX_ERROR);
            return NGX_ERROR;
        }
        conn->pool = ctx->conn_pool;
        ctx->ka_born = ngx_current_msec;
    } else {
        conn->pool = ctx->pool;
    }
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
     * SNI: use host without port.  Skip pure numeric IPs  many servers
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
        if (ctx->send_data == NULL
            || ctx->send_data->pos == ctx->send_data->start)
        {
            if (_req_ka_try_retry(ctx) != NGX_DECLINED) {
                return;
            }
        }
        _req_finalize(ctx, NGX_ETIMEDOUT);
        return;
    }

    if (c->error || wev->error) {
        if (_req_ka_try_retry(ctx) != NGX_DECLINED) {
            return;
        }
        _req_finalize(ctx, NGX_ERROR);
        return;
    }

    /*
     * Detect failed non-blocking connect via SO_ERROR.
     * Required for the pure-TCP success-after-connect path (no send()),
     * and as a portable fallback when the event module has not yet
     * marked c->error / wev->error.  Only check while nothing has been
     * written yet  after the first successful send the socket is known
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
            if (_req_ka_try_retry(ctx) != NGX_DECLINED) {
                return;
            }
            _req_finalize(ctx, NGX_ERROR);
            return;
        }
    }

    if (ctx->ssl) {
        if (!c->ssl) {
            if (_req_ssl_init(ctx) != NGX_OK) {
                if (_req_ka_try_retry(ctx) != NGX_DECLINED) {
                    return;
                }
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
        if (_req_ka_try_retry(ctx) != NGX_DECLINED) {
            return;
        }
        _req_finalize(ctx, NGX_ERROR);
        return;
    }
    if (sent > 0) {
        ctx->send_data->pos += sent;

        if ((size_t) sent == (size_t) size) {
            if (wev->timer_set) {
                ngx_del_timer(wev);
            }
            wev->handler = _req_empty_handler;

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
        if (_req_ka_try_retry(ctx) != NGX_DECLINED) {
            return;
        }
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
            if (_req_http_ka_enabled(ctx)) {
                ngx_int_t  hrc = _req_http_try_complete(ctx);

                if (hrc == NGX_OK) {
                    _req_finalize(ctx, NGX_OK);
                    return;
                }
                if (hrc == NGX_ERROR) {
                    _req_finalize(ctx, NGX_ERROR);
                    return;
                }
            }
            continue;
        }

        if (n == NGX_AGAIN) {
            if (ngx_handle_read_event(rev, 0) != NGX_OK) {
                _req_finalize(ctx, NGX_ERROR);
            }
            return;
        }

        if (n == 0) {
            if ((!ctx->recv_data
                 || ctx->recv_data->last == ctx->recv_data->pos)
                && _req_ka_try_retry(ctx) != NGX_DECLINED)
            {
                return;
            }
            _req_finalize(ctx, NGX_OK);
            return;
        }

        if (_req_ka_try_retry(ctx) != NGX_DECLINED) {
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
    if ((ctx->result == NGX_OK) &&
        (!ctx->recv_data || (ctx->recv_data->last == ctx->recv_data->pos)))
    {
        if (ctx->proto_type == NGX_HEALTHCHECK_PROTO_HTTP
            || ctx->proto_type == NGX_HEALTHCHECK_PROTO_GRPC)
        {
            ctx->result = NGX_DECLINED;
        }
    }

    c = ctx->conn.connection;
    if (c) {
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
    }

    if (ctx->on_complete) {
        ctx->on_complete(ctx);
        ctx->on_complete = NULL;
    }

    if (c && ctx->result == NGX_OK
        && _req_http_ka_enabled(ctx)
        && ctx->http_msg_ready
        && !ctx->http_chunked
        && !ctx->http_peer_close
        && !ctx->http_leftover
        && ctx->conn_pool)
    {
        if (_req_ka_park(ctx) != NGX_OK) {
            c = ctx->conn.connection;
            if (c) {
                c->data = NULL;
                ngx_close_connection(c);
                ctx->conn.connection = NULL;
            }
            if (ctx->conn_pool) {
                ngx_destroy_pool(ctx->conn_pool);
                ctx->conn_pool = NULL;
            }
        }
    } else if (c) {
        c->data = NULL;
        ngx_close_connection(c);
        ctx->conn.connection = NULL;
        if (ctx->conn_pool) {
            ngx_destroy_pool(ctx->conn_pool);
            ctx->conn_pool = NULL;
        }
    } else if (ctx->conn_pool) {
        ngx_destroy_pool(ctx->conn_pool);
        ctx->conn_pool = NULL;
    }

    pool = ctx->pool;
    ctx->pool = NULL;

    if (pool) {
        ngx_destroy_pool(pool);
    }
}

/* ================ Common Management ================== */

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
    static const char req_fmt_close[] =
        "GET %V HTTP/1.1\r\n"
        "Host: %V\r\n"
        "User-Agent: nginx-healthcheck\r\n"
        "Connection: close\r\n\r\n";
    static const char req_fmt_ka[] =
        "GET %V HTTP/1.1\r\n"
        "Host: %V\r\n"
        "User-Agent: nginx-healthcheck\r\n"
        "Connection: keep-alive\r\n\r\n";
    const char *req_fmt = (ctx->hc_http && ctx->hc_http->keepalive_time > 0)
                          ? req_fmt_ka : req_fmt_close;

    if (!size) {
        return sizeof(req_fmt_ka) + uri.len + host.len;
    }

    u_char *end = ngx_slprintf(data, data + size, req_fmt, &uri, &host);
    return (size_t)(end - data);
}

static size_t
_reqmng_grpc_generate(reqmng_ctx_t *ctx, u_char *data, size_t size)
{
    ngx_str_t authority = ctx->host.len ? ctx->host
                                        : (ctx->conn_name.len ? ctx->conn_name
                                                              : (ngx_str_t)ngx_string("localhost"));
    ngx_str_t scheme    = ctx->ssl ? (ngx_str_t)ngx_string("https")
                                   : (ngx_str_t)ngx_string("http");

    static const u_char h_method[] = {
        0x00, 0x07, 0x3a, 0x6d, 0x65, 0x74, 0x68, 0x6f, 0x64,
        0x04, 0x50, 0x4f, 0x53, 0x54
    };
    static const u_char h_path[] = {
        0x00, 0x05, 0x3a, 0x70, 0x61, 0x74, 0x68,
        0x1c,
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

    size_t scheme_hpack = 1 + 8 + 1 + scheme.len;
    size_t auth_hpack   = 1 + 11 + 1 + authority.len;

    size_t hpack_len = sizeof(h_method) + sizeof(h_path)
                     + scheme_hpack + auth_hpack
                     + sizeof(h_ctype) + sizeof(h_te);

    size_t total = 24 + 9 + 9 + hpack_len + 9 + 5;

    if (!size) {
        return total;
    }
    if (size < total) {
        return 0;
    }

    u_char *p = data;
    static const u_char preface[24] =
        "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    p = ngx_cpymem(p, preface, 24);

    /* empty SETTINGS */
    *p++ = 0; *p++ = 0; *p++ = 0;
    *p++ = 0x04;
    *p++ = 0x00;
    *p++ = 0; *p++ = 0; *p++ = 0; *p++ = 0;

    /* HEADERS stream 1, END_HEADERS */
    *p++ = (u_char) ((hpack_len >> 16) & 0xff);
    *p++ = (u_char) ((hpack_len >> 8) & 0xff);
    *p++ = (u_char) (hpack_len & 0xff);
    *p++ = 0x01;
    *p++ = 0x04;
    *p++ = 0; *p++ = 0; *p++ = 0; *p++ = 1;

    p = ngx_cpymem(p, h_method, sizeof(h_method));
    p = ngx_cpymem(p, h_path, sizeof(h_path));

    *p++ = 0x00;
    *p++ = 0x07;
    p = ngx_cpymem(p, (u_char *) ":scheme", 7);
    *p++ = (u_char) scheme.len;
    p = ngx_cpymem(p, scheme.data, scheme.len);

    *p++ = 0x00;
    *p++ = 0x0a;
    p = ngx_cpymem(p, (u_char *) ":authority", 10);
    *p++ = (u_char) authority.len;
    p = ngx_cpymem(p, authority.data, authority.len);

    p = ngx_cpymem(p, h_ctype, sizeof(h_ctype));
    p = ngx_cpymem(p, h_te, sizeof(h_te));

    /* DATA stream 1, END_STREAM, uncompressed empty protobuf */
    *p++ = 0; *p++ = 0; *p++ = 5;
    *p++ = 0x00;
    *p++ = 0x01;
    *p++ = 0; *p++ = 0; *p++ = 0; *p++ = 1;
    *p++ = 0x00;
    *p++ = 0; *p++ = 0; *p++ = 0; *p++ = 0;

    return (size_t) (p - data);
}

static void
_reqmng_on_complete(reqmng_ctx_t *ctx)
{
    ngx_healthcheck_reqmng_info_t  info;

    if (ctx->u_on_complete == NULL) {
        return;
    }

    ngx_memzero(&info, sizeof(info));
    info.module_type = ctx->module_type;
    info.proto_type  = ctx->proto_type;
    info.sockaddr    = (struct sockaddr *) &ctx->sockaddr;
    info.socklen     = ctx->socklen;
    info.conn_name   = &ctx->conn_name;
    info.reqmng      = ctx;
    info.result      = ctx->result;
    info.rt_msec     = NGX_HC_RT_NONE;
    if (ctx->rt_armed) {
        ngx_msec_t  now = ngx_current_msec;

        info.rt_msec = (now >= ctx->rt_start) ? (now - ctx->rt_start) : 0;
    }
    info.u_data_ctx  = ctx->u_data_ctx;
    info.u_data_pool = ctx->u_data_pool;
    info.u_data      = ctx->u_data;

    ctx->u_on_complete(&info);
    ctx->u_on_complete = NULL;
}

static void
_reqmng_udp_tcp_on_complete_check_match(reqmng_ctx_t *ctx)
{
    ngx_healthcheck_stream_match_t *m = ctx->hc_stream->match;
    ngx_str_t                      *expect;
    ngx_regex_t                   **expect_re;
    ngx_uint_t                     *expect_cmp;
    ngx_str_t                       recv;
    ngx_uint_t                      i;

    if (m && m->expect.nelts) {
        expect = m->expect.elts;
        expect_re = m->expect_re.elts;
        expect_cmp = m->expect_cmp.elts;

        recv.data = ctx->recv_data ? ctx->recv_data->pos : (u_char *) "";
        recv.len  = ctx->recv_data ? (size_t)(ctx->recv_data->last - ctx->recv_data->pos) : 0;

        ctx->result = NGX_OK;
        for (i = 0; i < m->expect.nelts; i++) {
            if (*expect_cmp == NGX_HEALTHCHECK_CMP_EQ) {
                ctx->result = (recv.len == expect->len
                               && ngx_memcmp(recv.data, expect->data, recv.len) == 0)
                              ? NGX_OK : NGX_ERROR;
            } else if (*expect_cmp == NGX_HEALTHCHECK_CMP_NE) {
                ctx->result = (recv.len == expect->len
                               && ngx_memcmp(recv.data, expect->data, recv.len) == 0)
                              ? NGX_ERROR : NGX_OK;
            } else if (*expect_cmp == NGX_HEALTHCHECK_CMP_LK) {
                ctx->result = ngx_regex_exec(*expect_re, &recv, NULL, 0) >= 0
                              ? NGX_OK : NGX_ERROR;
            } else if (*expect_cmp == NGX_HEALTHCHECK_CMP_NL) {
                ctx->result = ngx_regex_exec(*expect_re, &recv, NULL, 0)
                              == NGX_REGEX_NO_MATCHED ? NGX_OK : NGX_ERROR;
            }
            if (ctx->result != NGX_OK) {
                break;
            }
            expect++;
            expect_re++;
            expect_cmp++;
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

    if (ctx->hc_http->match == NULL) {
        ctx->result = (code_i >= 200 && code_i < 400) ? NGX_OK : NGX_ERROR;
        return ctx->result;
    }

    {
        ngx_healthcheck_http_match_t *m = ctx->hc_http->match;
        ngx_uint_t                   *mins = m->stat_codes_min.elts;
        ngx_uint_t                   *maxs = m->stat_codes_max.elts;
        ngx_uint_t                   *nots = m->stat_codes_not.elts;
        ngx_uint_t                    i, has_pos = 0, matched_pos = 0;

        if (m->stat_codes_min.nelts == 0) {
            ctx->result = NGX_OK;
            return ctx->result;
        }

        for (i = 0; i < m->stat_codes_min.nelts; i++) {
            ngx_uint_t lo = mins[i];
            ngx_uint_t hi = (m->stat_codes_max.nelts > i) ? maxs[i] : lo;
            ngx_uint_t in = ((ngx_uint_t) code_i >= lo
                             && (ngx_uint_t) code_i <= hi);
            ngx_uint_t is_not = (m->stat_codes_not.nelts > i) ? nots[i] : 0;

            if (is_not) {
                if (in) {
                    ctx->result = NGX_ERROR;
                    return ctx->result;
                }
            } else {
                has_pos = 1;
                if (in) {
                    matched_pos = 1;
                }
            }
        }

        ctx->result = (!has_pos || matched_pos) ? NGX_OK : NGX_ERROR;
        return ctx->result;
    }
}

static ngx_int_t
_reqmng_http_on_complete_check_header(reqmng_ctx_t *ctx, ngx_str_t *name,
                                      ngx_str_t *value, ngx_uint_t *pe_seen)
{
    ngx_healthcheck_http_match_t *m;
    ngx_str_t                    *rname, *rval;
    ngx_regex_t                 **rval_re;
    ngx_uint_t                   *rcmp;
    ngx_uint_t                    i;

    ngx_log_debug(NGX_LOG_DEBUG_HTTP, ctx->log, 0,
                  "_reqmng_http_on_complete_check_header:: header name: \"%V\", header value: \"%V\"",
                  name, value);

    if (!ctx->hc_http || !ctx->hc_http->match) {
        return NGX_OK;
    }
    m = ctx->hc_http->match;
    if (m->head_cmp.nelts == 0) {
        return NGX_OK;
    }

    rname = m->head_names.elts;
    rval = m->head_vals.elts;
    rval_re = m->head_vals_re.elts;
    rcmp = m->head_cmp.elts;

    for (i = 0; i < m->head_cmp.nelts; i++) {
        /* Header names are compared case-sensitively (H38). */
        if (rname[i].len != name->len
            || ngx_strncmp(rname[i].data, name->data, name->len) != 0)
        {
            continue;
        }

        if (rcmp[i] == NGX_HEALTHCHECK_CMP_PE
            || rcmp[i] == NGX_HEALTHCHECK_CMP_EQ
            || rcmp[i] == NGX_HEALTHCHECK_CMP_NE
            || rcmp[i] == NGX_HEALTHCHECK_CMP_LK
            || rcmp[i] == NGX_HEALTHCHECK_CMP_NL)
        {
            if (pe_seen) {
                pe_seen[i] = 1;
            }
        }

        if (rcmp[i] == NGX_HEALTHCHECK_CMP_NP) {
            ctx->result = NGX_ERROR;
            return ctx->result;
        } else if (rcmp[i] == NGX_HEALTHCHECK_CMP_PE) {
            ctx->result = NGX_OK;
        } else if (rcmp[i] == NGX_HEALTHCHECK_CMP_EQ) {
            ctx->result = (rval[i].len == value->len
                           && ngx_strncmp(rval[i].data, value->data, value->len) == 0)
                          ? NGX_OK : NGX_ERROR;
        } else if (rcmp[i] == NGX_HEALTHCHECK_CMP_NE) {
            ctx->result = (rval[i].len == value->len
                           && ngx_strncmp(rval[i].data, value->data, value->len) == 0)
                          ? NGX_ERROR : NGX_OK;
        } else if (rcmp[i] == NGX_HEALTHCHECK_CMP_LK) {
            ctx->result = (rval_re[i]
                           && ngx_regex_exec(rval_re[i], value, NULL, 0) >= 0)
                          ? NGX_OK : NGX_ERROR;
        } else if (rcmp[i] == NGX_HEALTHCHECK_CMP_NL) {
            ctx->result = (rval_re[i]
                           && ngx_regex_exec(rval_re[i], value, NULL, 0)
                              == NGX_REGEX_NO_MATCHED)
                          ? NGX_OK : NGX_ERROR;
        }

        if (ctx->result != NGX_OK) {
            return ctx->result;
        }
    }

    return NGX_OK;
}

static ngx_int_t
_reqmng_http_on_complete_check_headers_present(reqmng_ctx_t *ctx,
                                               ngx_uint_t *pe_seen)
{
    ngx_healthcheck_http_match_t *m;
    ngx_str_t                    *rname;
    ngx_uint_t                   *rcmp;
    ngx_uint_t                    i;

    if (!ctx->hc_http || !ctx->hc_http->match || pe_seen == NULL) {
        return NGX_OK;
    }
    m = ctx->hc_http->match;
    rname = m->head_names.elts;
    rcmp = m->head_cmp.elts;

    for (i = 0; i < m->head_cmp.nelts; i++) {
        if (rcmp[i] == NGX_HEALTHCHECK_CMP_PE
            || rcmp[i] == NGX_HEALTHCHECK_CMP_EQ
            || rcmp[i] == NGX_HEALTHCHECK_CMP_NE
            || rcmp[i] == NGX_HEALTHCHECK_CMP_LK
            || rcmp[i] == NGX_HEALTHCHECK_CMP_NL)
        {
            if (!pe_seen[i]) {
                ngx_log_debug(NGX_LOG_DEBUG_HTTP, ctx->log, 0,
                              "_reqmng_http_on_complete_check_headers_present:: "
                              "required header \"%V\" is missing", &rname[i]);
                ctx->result = NGX_ERROR;
                return NGX_ERROR;
            }
        }
    }
    return NGX_OK;
}

static ngx_int_t
_reqmng_http_on_complete_check_body(reqmng_ctx_t *ctx, ngx_str_t *b)
{
    ngx_healthcheck_http_match_t *m;
    ngx_str_t                    *val;
    ngx_regex_t                 **val_re;
    ngx_uint_t                   *cmp;
    ngx_uint_t                    i;

    if (!ctx->hc_http || !ctx->hc_http->match) {
        return NGX_OK;
    }
    m = ctx->hc_http->match;
    if (m->body_cmp.nelts == 0) {
        return NGX_OK;
    }

    val = m->body_vals.elts;
    val_re = m->body_vals_re.elts;
    cmp = m->body_cmp.elts;

    for (i = 0; i < m->body_cmp.nelts; i++) {
        if (*cmp == NGX_HEALTHCHECK_CMP_EQ) {
            ctx->result = (b->len == val->len
                           && ngx_memcmp(b->data, val->data, b->len) == 0)
                          ? NGX_OK : NGX_ERROR;
        } else if (*cmp == NGX_HEALTHCHECK_CMP_NE) {
            ctx->result = (b->len == val->len
                           && ngx_memcmp(b->data, val->data, b->len) == 0)
                          ? NGX_ERROR : NGX_OK;
        } else if (*cmp == NGX_HEALTHCHECK_CMP_LK) {
            if (val_re[i] == NULL) {
                ctx->result = NGX_ERROR;
            } else {
                ctx->result = ngx_regex_exec(val_re[i], b, NULL, 0) >= 0
                              ? NGX_OK : NGX_ERROR;
            }
        } else if (*cmp == NGX_HEALTHCHECK_CMP_NL) {
            if (val_re[i] == NULL) {
                ctx->result = NGX_ERROR;
            } else if (!b->len) {
                ctx->result = NGX_OK;
            } else {
                ctx->result = ngx_regex_exec(val_re[i], b, NULL, 0)
                              == NGX_REGEX_NO_MATCHED ? NGX_OK : NGX_ERROR;
            }
        }

        if (ctx->result != NGX_OK) {
            return ctx->result;
        }
        val++;
        cmp++;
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
        if (ctx->hc_http && ctx->hc_http->match
            && ctx->hc_http->match->head_cmp.nelts > 0)
        {
            nheaders = ctx->hc_http->match->head_cmp.nelts;
            pe_seen = ngx_pcalloc(ctx->pool, nheaders * sizeof(ngx_uint_t));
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

    *serving = -1;

    while (p < end) {
        uint64_t tag, n;
        u_char   wt;

        p = _reqmng_grpc_read_varint(p, end, &tag);
        if (p == NULL) {
            return NGX_ERROR;
        }
        wt = (u_char) (tag & 7);
        if ((tag >> 3) == 1 && wt == 0) {
            p = _reqmng_grpc_read_varint(p, end, &n);
            if (p == NULL) {
                return NGX_ERROR;
            }
            *serving = (ngx_int_t) n;
            return NGX_OK;
        }
        if (wt == 0) {
            p = _reqmng_grpc_read_varint(p, end, &n);
            if (p == NULL) {
                return NGX_ERROR;
            }
        } else if (wt == 1) {
            if (p + 8 > end) {
                return NGX_ERROR;
            }
            p += 8;
        } else if (wt == 2) {
            p = _reqmng_grpc_read_varint(p, end, &n);
            if (p == NULL || p + n > end) {
                return NGX_ERROR;
            }
            p += (size_t) n;
        } else if (wt == 5) {
            if (p + 4 > end) {
                return NGX_ERROR;
            }
            p += 4;
        } else {
            return NGX_ERROR;
        }
    }
    return NGX_OK;
}

static ngx_int_t
_reqmng_grpc_scan_trailers(const u_char *p, size_t len)
{
    static const u_char key[] = "grpc-status";
    const u_char *end = p + len;
    const u_char *q;

    q = ngx_strlcasestrn((u_char *) p, (u_char *) end, (u_char *) key, sizeof(key) - 2);
    if (q == NULL) {
        return -1;
    }
    q += sizeof(key) - 1;
    while (q < end && (*q == ' ' || *q == ':' || *q == '"')) {
        q++;
    }
    if (q < end && *q == '0') {
        return 1;
    }
    if (q < end && *q >= '1' && *q <= '9') {
        return 0;
    }
    return -1;
}

static void
_reqmng_grpc_on_complete(reqmng_ctx_t *ctx)
{
    ngx_buf_t   *b = ctx->recv_data;
    const u_char *buf;
    size_t        len, off;
    ngx_int_t     serving = -1;
    ngx_int_t     trailer_ok = -1;

    if (ctx->result != NGX_OK || b == NULL || b->last <= b->pos) {
        ctx->result = NGX_ERROR;
        _reqmng_on_complete(ctx);
        return;
    }

    buf = b->pos;
    len = (size_t) (b->last - b->pos);
    off = 0;

    while (off + 9 <= len) {
        uint32_t flen = ((uint32_t) buf[off] << 16)
                      | ((uint32_t) buf[off + 1] << 8)
                      |  (uint32_t) buf[off + 2];
        u_char   ftype = buf[off + 3];
        uint32_t sid = ((uint32_t) (buf[off + 5] & 0x7f) << 24)
                     | ((uint32_t) buf[off + 6] << 16)
                     | ((uint32_t) buf[off + 7] << 8)
                     |  (uint32_t) buf[off + 8];

        off += 9;
        if (off + flen > len) {
            break;
        }

        if (ftype == NGX_HC_H2_SETTINGS || ftype == NGX_HC_H2_PING
            || ftype == NGX_HC_H2_WINDOW_UPDATE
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

    {
        ngx_msec_t  t = 5000;

        if (ctx->hc_http && ctx->hc_http->timeout) {
            t = ctx->hc_http->timeout;
        } else if (ctx->hc_stream && ctx->hc_stream->timeout) {
            t = ctx->hc_stream->timeout;
        }
        ctx->tmout_conn = ctx->tmout_write = ctx->tmout_read = t;
    }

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

    len = ngx_sock_ntop((struct sockaddr *) &ctx->sockaddr, ctx->socklen,
                        buf, sizeof(buf), 0);
    if (len) {
        ctx->host.data = ngx_pcalloc(pool, len + 1);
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
    if (send_size == 0) {
        ngx_healthcheck_stream_match_t *m;
        ngx_uint_t                      empty_ok = 0;

        m = (ctx->hc_stream) ? ctx->hc_stream->match : NULL;
        if (ctx->proto_type == NGX_HEALTHCHECK_PROTO_TCP
            && (m == NULL || m->send.len == 0))
        {
            empty_ok = 1;
        } else if (m && m->send.len == 0) {
            empty_ok = 1;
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
        ctx->send_data = ngx_create_temp_buf(pool, 1);
        if (ctx->send_data == NULL) {
            ngx_log_error(NGX_LOG_ERR, ctx->log, 0,
                          "ngx_healthcheck_reqmng_sent: can't create temporary buffer");
            goto failed;
        }
    }

    ctx->rt_start = ngx_current_msec;
    ctx->rt_armed = 1;

    if (_req_http_ka_enabled(ctx) && _req_ka_reuse(ctx) == NGX_OK) {
        return NGX_OK;
    }

    if (_req_start(ctx) != NGX_OK) {
        *reqmng = NULL;
        return NGX_ERROR;
    }

    return NGX_OK;

failed:
    _req_finalize(ctx, NGX_ERROR);
    *reqmng = NULL;
    return NGX_ERROR;
}

void
ngx_healthcheck_reqmng_cancel_all(ngx_uint_t *epoch_slot)
{
    ngx_queue_t    *q, *next;
    reqmng_ctx_t   *ctx;

    if (ngx_hc_active_probes_init) {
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

    ngx_hc_ka_flush(epoch_slot);
}
