#include "ngx_healthcheck_requests.h"

struct ngx_healthcheck_reqmng_s {
    ngx_healthcheck_reqmng_conf_t conf;
    ngx_event_t                   timer_wait;
    ngx_peer_connection_t         conn;
    ngx_pool_t                   *conn_pool;
    ngx_buf_t                    *send_buf;
    ngx_buf_t                    *recv_buf;
};

/* ================ TCP/TLS ================== */

#define REQTCP_DATA_INIT_SIZE    1024
#define REQTCP_DATA_MAX_SIZE    ( 256 * 1024)

typedef struct reqtcp_ctx_s reqtcp_ctx_t;

typedef void (*reqtcp_complete_fn)(reqtcp_ctx_t *ctx);

struct reqtcp_ctx_s {
    ngx_addr_t              addr;
    ngx_buf_t              *send_data;
    ngx_buf_t              *recv_data;

    ngx_msec_t              tmout_conn;
    ngx_msec_t              tmout_send;
    ngx_msec_t              tmout_read;
    void                   *u_data;

    ngx_int_t               result;
    reqtcp_complete_fn      on_complete;

    ngx_peer_connection_t   conn;
    ngx_ssl_t              *ssl;
    ngx_pool_t             *pool;
    ngx_log_t              *log;
};

static ngx_int_t  reqtcp_preinit(reqtcp_ctx_t **ctx, ngx_healthcheck_reqmng_t *reqmng);
static ngx_int_t  reqtcp_start  (reqtcp_ctx_t  *ctx);
static ngx_int_t  reqtcp_cancel (reqtcp_ctx_t  *ctx);

static ngx_int_t _reqtcp_ssl_init(reqtcp_ctx_t *ctx);
static void      _reqtcp_ssl_handshake_on_complete(ngx_connection_t *c);

static void      _reqtcp_on_write (ngx_event_t  *wev);
static void      _reqtcp_on_read  (ngx_event_t  *rev);
static ngx_int_t _reqtcp_rd_resize(reqtcp_ctx_t *ctx);
static void      _reqtcp_finalize (reqtcp_ctx_t *ctx, ngx_int_t rc);


static ngx_int_t
reqtcp_preinit(reqtcp_ctx_t **ctx, ngx_healthcheck_reqmng_t *reqmng)
{
    ngx_pool_t *pool = ngx_create_pool(REQTCP_DATA_INIT_SIZE * 2, ngx_cycle->log);
    if (pool == NULL) {
        ngx_log_error(NGX_LOG_ERR, reqmng->conf.cycle->log, 0,
                      "reqtcp_preinit:: can't create temporary pool");
        return NGX_ERROR;
    }
    if ((*ctx = ngx_pcalloc(pool, sizeof(reqtcp_ctx_t))) == NULL) {
        ngx_log_error(NGX_LOG_ERR, reqmng->conf.cycle->log, 0,
                      "reqtcp_preinit:: can't allocate ctx structure on pool");
        ngx_destroy_pool(pool);
        return NGX_ERROR;
    }
    (*ctx)->pool = pool;
    (*ctx)->log  = reqmng->conf.cycle->log;
    (*ctx)->tmout_conn = 2000;
    (*ctx)->tmout_send = 2000;
    (*ctx)->tmout_read = 5000;

    return NGX_OK;
}

static ngx_int_t
reqtcp_start(reqtcp_ctx_t *ctx)
{
    ctx->result    = NGX_EAGAIN;
    ctx->recv_data = NULL;

    if (!ctx->addr.sockaddr || !ctx->send_data || (ctx->send_data->last <= ctx->send_data->pos)) {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0,
                      "reqtcp_start:: context doesn't initialized properly");
        _reqtcp_finalize(ctx, NGX_ERROR);
    }
    ctx->conn = (ngx_peer_connection_t) {
        .sockaddr = ctx->addr.sockaddr,
        .socklen = ctx->addr.socklen,
        .name = &ctx->addr.name,
        .get = ngx_event_get_peer,
        .log = ctx->log,
        .log_error = NGX_ERROR_ERR
    };
    ngx_int_t rc = ngx_event_connect_peer(&ctx->conn);

    if (rc == NGX_ERROR || rc == NGX_BUSY || rc == NGX_DECLINED) {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0,
                      "reqtcp_start:: peer connection doesn't initialized properly");
        _reqtcp_finalize(ctx, NGX_ERROR);
        return NGX_ERROR;
    }
    ctx->conn.connection->data = ctx;
    ctx->conn.connection->pool = ctx->pool;
    ctx->conn.connection->write->handler = _reqtcp_on_write;
    ctx->conn.connection->read->handler  = _reqtcp_on_read;

    ngx_add_timer(ctx->conn.connection->write, ctx->tmout_conn);
    ngx_add_timer(ctx->conn.connection->read,  ctx->tmout_conn);

    if (ctx->ssl) {
        if (rc == NGX_OK) {
            if (_reqtcp_ssl_init(ctx) != NGX_OK) {
                _reqtcp_finalize(ctx, NGX_ERROR);
                return NGX_ERROR;
            }
        }
        return NGX_OK;
    }

    if (rc == NGX_OK) {
        _reqtcp_on_write(ctx->conn.connection->write);
    }
    return NGX_OK;
}

static ngx_int_t
reqtcp_cancel(reqtcp_ctx_t *ctx)
{
    return NGX_OK;
}

static ngx_int_t
_reqtcp_ssl_init(reqtcp_ctx_t *ctx)
{
    ngx_connection_t  *c = ctx->conn.connection;

    if (ngx_ssl_create_connection(ctx->ssl, c,
                                  NGX_SSL_BUFFER | NGX_SSL_CLIENT) != NGX_OK)  {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0,
                      "_reqtcp_ssl_init:: ngx_ssl_create_connection failed");
        return NGX_ERROR;
    }
    if (ctx->addr.name.len > 0) {
        if (SSL_set_tlsext_host_name(c->ssl->connection,
                                     (char *) ctx->addr.name.data) == 0) {
            ngx_ssl_error(NGX_LOG_ERR, ctx->log, 0,
                          "_reqtcp_ssl_init:: SNI check on \"%V\" was failed", &ctx->addr.name);
            return NGX_ERROR;
        }
    }

    ngx_int_t rc = ngx_ssl_handshake(c);

    if (rc == NGX_AGAIN) {
        c->ssl->handler = _reqtcp_ssl_handshake_on_complete;
        return NGX_OK;

    } else if (rc != NGX_OK) {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0,
                      "_reqtcp_ssl_init:: handshake failed with %V", ctx->conn.name);
        return NGX_ERROR;
    } else {
        _reqtcp_ssl_handshake_on_complete(c);
        return NGX_OK;
    }
}

static void
_reqtcp_ssl_handshake_on_complete(ngx_connection_t *c)
{
    reqtcp_ctx_t *ctx = c->data;

    if (!c->ssl->handshaked) {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0,
                      "_reqtcp_ssl_handshake_on_complete:: failed with %V", ctx->conn.name);
        _reqtcp_finalize(ctx, NGX_ERROR);
        return;
    }

    c->write->handler = _reqtcp_on_write;
    c->read->handler  = _reqtcp_on_read;

    if (c->write->timer_set) {
        ngx_del_timer(c->write);
    }
    ngx_add_timer(c->write, ctx->tmout_send);

    _reqtcp_on_write(c->write);
}

static void
_reqtcp_on_write(ngx_event_t  *wev)
{
    ngx_connection_t *c   = wev->data;
    reqtcp_ctx_t     *ctx = c->data;

    if (wev->timedout) {
        ngx_log_error(NGX_LOG_ERR, wev->log, NGX_ETIMEDOUT,
                      "_reqtcp_on_write:: connect/send timeout to %V", ctx->conn.name);
        _reqtcp_finalize(ctx, NGX_ETIMEDOUT);
        return;
    }

    if (ctx->ssl) {
        if (!c->ssl) {
            if (_reqtcp_ssl_init(ctx) != NGX_OK) {
                _reqtcp_finalize(ctx, NGX_ERROR);
            }
            return;
        }
        if (!c->ssl->handshaked) {
            return;
        }
    }

    ssize_t size = ctx->send_data->last - ctx->send_data->pos;
    ssize_t sent = c->send(c, ctx->send_data->pos, size);

    if (sent == NGX_ERROR) {
        _reqtcp_finalize(ctx, NGX_ERROR);
        return;
    }
    if (sent > 0) {
        ctx->send_data->pos += sent;

        if ((size_t) sent == (size_t) size) {
            /* all data was sent */
            if (wev->timer_set) {
                ngx_del_timer(wev);
            }
            wev->handler = ngx_http_empty_handler;

            ngx_add_timer(c->read, ctx->tmout_read);

            if (ngx_handle_write_event(wev, 0) != NGX_OK) {
                _reqtcp_finalize(ctx, NGX_ERROR);
            }
            return;
        }
    }

    if (!wev->timer_set) {
        ngx_add_timer(wev, ctx->tmout_send);
    }

    if (ngx_handle_write_event(wev, 0) != NGX_OK) {
        _reqtcp_finalize(ctx, NGX_ERROR);
    }
}

static void
_reqtcp_on_read(ngx_event_t  *rev)
{
    ngx_connection_t  *c = rev->data;
    reqtcp_ctx_t      *ctx = c->data;

    if (rev->timedout) {
        ngx_log_error(NGX_LOG_ERR, rev->log, NGX_ETIMEDOUT,
                      "_reqtcp_on_read:: read timeout from %V", ctx->conn.name);
        _reqtcp_finalize(ctx, NGX_ETIMEDOUT);
        return;
    }

    for ( ;; ) {
        if (!ctx->recv_data || ctx->recv_data->last == ctx->recv_data->end) {
            if (_reqtcp_rd_resize(ctx) != NGX_OK) {
                _reqtcp_finalize(ctx, NGX_ERROR);
                return;
            }
        }
        ssize_t size = ctx->recv_data->end - ctx->recv_data->last;
        ssize_t recv = c->recv(c, ctx->recv_data->last, size);

        if (recv > 0) {
            ctx->recv_data->last += recv;
            continue;
        }

        if (recv == NGX_AGAIN) {
            if (ngx_handle_read_event(rev, 0) != NGX_OK) {
                _reqtcp_finalize(ctx, NGX_ERROR);
            }
            return;
        }

        if (recv == 0) {
            size_t len = (ctx->recv_data) ? (ctx->recv_data->last - ctx->recv_data->pos) : 0;
            _reqtcp_finalize(ctx, len > 0 ? NGX_OK : NGX_ERROR);
            return;
        }

        _reqtcp_finalize(ctx, NGX_ERROR);
        return;
    }
}

static ngx_int_t
_reqtcp_rd_resize(reqtcp_ctx_t *ctx)
{
    if (ctx->recv_data == NULL) {
        if ((ctx->recv_data = ngx_create_temp_buf(ctx->pool, REQTCP_DATA_INIT_SIZE)) == NULL) {
            ngx_log_error(NGX_LOG_ERR, ngx_cycle->log, 0,
                          "_reqtcp_rd_resize:: can't create temporary buffer");
            return NGX_ERROR;
        }
        return NGX_OK;
    }
    size_t new_size = (ctx->recv_data->end - ctx->recv_data->start) * 2;

    if (new_size > REQTCP_DATA_MAX_SIZE) {
        ngx_log_error(NGX_LOG_ERR, ngx_cycle->log, 0,
                      "_reqtcp_rd_resize:: response too large (>%uz)",
                      (size_t) REQTCP_DATA_MAX_SIZE);
        return NGX_ERROR;
    }

    ngx_buf_t *new_buf = ngx_create_temp_buf(ctx->pool, new_size);
    if (new_buf == NULL) {
        ngx_log_error(NGX_LOG_ERR, ngx_cycle->log, 0,
                      "_reqtcp_rd_resize:: can't create temporary buffer");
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
_reqtcp_finalize(reqtcp_ctx_t *ctx, ngx_int_t rc)
{
    if (!ctx) {
        return;
    }
    ctx->result = rc;

    if (ctx->conn.connection) {
        ngx_close_connection(ctx->conn.connection);
        ctx->conn.connection = NULL;
    }
    if (ctx->on_complete) {
        ctx->on_complete(ctx);
    }
    if (ctx->pool) {
        ngx_destroy_pool(ctx->pool);
    }
}

/* ================ Common Management ================== */


static void _reqmng_tcp_on_complete(reqtcp_ctx_t *ctx)
{
    if (ctx->result == NGX_OK && ctx->recv_data) {
        size_t len = ctx->recv_data->last - ctx->recv_data->pos;

        ngx_log_error(NGX_LOG_ERR, ctx->log, 0, "_reqmng_tcp_on_complete:: %V -> %uz bytes: \"%*s\"",
                      &ctx->addr.name, len, len, ctx->recv_data->pos);
    } else {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0, "_reqmng_tcp_on_complete:: %V failed, result=%i",
                      &ctx->addr.name, ctx->result);
    }
}

static void
_reqmng_tcp_on_time(ngx_event_t *tev)
{
    ngx_healthcheck_reqmng_t *rm_ctx = tev->data;
    reqtcp_ctx_t             *rt_ctx = NULL;

    if (reqtcp_preinit(&rt_ctx, rm_ctx) != NGX_OK) {
        _reqtcp_finalize(rt_ctx, NGX_ERROR);
        goto add_timer;
    }
    rt_ctx->ssl  = rm_ctx->conf.ssl;
    static const char *addr = "127.0.0.1:4443";
    if (ngx_parse_addr_port(rt_ctx->pool, &rt_ctx->addr, (u_char *)addr, ngx_strlen(addr)) != NGX_OK) {

        ngx_log_error(NGX_LOG_ERR, rt_ctx->log, 0,
                      "_reqmng_tcp_on_time:: can't create ngx addr structure from %s", addr);
        _reqtcp_finalize(rt_ctx, NGX_ERROR);
        goto add_timer;
    }
    rt_ctx->addr.name.data = (u_char *)addr;
    rt_ctx->addr.name.len  = ngx_strlen(addr);

    static const char *send_data = "request string to TLS server";
    if ((rt_ctx->send_data = ngx_create_temp_buf(rt_ctx->pool, ngx_strlen(send_data))) == NULL) {

        ngx_log_error(NGX_LOG_ERR, rt_ctx->log, 0,
                      "_reqmng_tcp_on_time:: can't create temporary buffer");
        _reqtcp_finalize(rt_ctx, NGX_ERROR);
        goto add_timer;
    }
    rt_ctx->send_data->last = ngx_cpymem(rt_ctx->send_data->pos, send_data, ngx_strlen(send_data));

    rt_ctx->on_complete = _reqmng_tcp_on_complete;

    reqtcp_start(rt_ctx);

add_timer:
    if (!ngx_exiting && !ngx_terminate) {
        ngx_add_timer(&rm_ctx->timer_wait, 2000);
    }
}

ngx_int_t
ngx_healthcheck_reqmng_init(ngx_healthcheck_reqmng_t **reqmng, ngx_healthcheck_reqmng_conf_t *conf)
{
    *reqmng = ngx_pcalloc(conf->cycle->pool, sizeof(ngx_healthcheck_reqmng_t));
    if (! *reqmng) {
        ngx_log_error(NGX_LOG_EMERG, conf->cycle->log, 0, "ngx_pcalloc allocation failed");
        return NGX_ERROR;
    }
    (*reqmng)->conf = *conf;
    (*reqmng)->timer_wait = (ngx_event_t) {
        .log     = conf->cycle->log,
        .handler = _reqmng_tcp_on_time,
        .data    = *reqmng
    };
    ngx_add_timer(&(*reqmng)->timer_wait, 2000);

    return NGX_OK;
}

ngx_int_t
ngx_healthcheck_reqmng_destroy(ngx_healthcheck_reqmng_t *reqmng)
{
    reqtcp_cancel(NULL);
    return NGX_OK;
}


