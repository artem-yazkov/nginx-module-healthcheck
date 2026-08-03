#include "ngx_healthcheck_requests.h"

typedef ngx_healthcheck_reqmng_t reqmng_ctx_t;

typedef void (*reqtcp_complete_fn)(reqmng_ctx_t *ctx);

typedef struct reqtcp_ctx_s {
    ngx_pool_t             *pool;
    ngx_peer_connection_t   conn;
    ngx_buf_t              *send_data;
    ngx_buf_t              *recv_data;

    ngx_int_t               result;
    reqtcp_complete_fn      on_complete;
} reqtcp_ctx_t;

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
    reqtcp_ctx_t                          reqtcp;

    ngx_healthcheck_reqmng_on_complete_t *on_complete;
    void                                 *u_data;
};

/* ================ TCP/TLS stream processor ================== */

#define REQTCP_DATA_INIT_SIZE    1024
#define REQTCP_DATA_MAX_SIZE    ( 256 * 1024)

static ngx_int_t _reqtcp_start (reqmng_ctx_t *ctx);

static ngx_int_t _reqtcp_ssl_init(reqmng_ctx_t *ctx);
static void      _reqtcp_ssl_handshake_on_complete(ngx_connection_t *c);

static void      _reqtcp_on_write (ngx_event_t  *wev);
static void      _reqtcp_on_read  (ngx_event_t  *rev);
static ngx_int_t _reqtcp_rd_resize(reqmng_ctx_t *ctx);
static void      _reqtcp_finalize (reqmng_ctx_t *ctx, ngx_int_t rc);

static ngx_int_t
_reqtcp_start(reqmng_ctx_t *ctx)
{
    ctx->reqtcp.result    = NGX_EAGAIN;
    ctx->reqtcp.recv_data = NULL;

    ctx->reqtcp.conn = (ngx_peer_connection_t) {
        .sockaddr = ctx->addr->sockaddr,
        .socklen = ctx->addr->socklen,
        .name = &ctx->addr->name,
        .get = ngx_event_get_peer,
        .log = ctx->log,
        .log_error = NGX_ERROR_ERR
    };
    ngx_int_t rc = ngx_event_connect_peer(&ctx->reqtcp.conn);

    if (rc == NGX_ERROR || rc == NGX_BUSY || rc == NGX_DECLINED) {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0,
                      "reqtcp_start:: peer connection doesn't initialized properly");
        _reqtcp_finalize(ctx, NGX_ERROR);
        return NGX_ERROR;
    }
    ctx->reqtcp.conn.connection->data = ctx;
    ctx->reqtcp.conn.connection->pool = ctx->reqtcp.pool;
    ctx->reqtcp.conn.connection->write->handler = _reqtcp_on_write;
    ctx->reqtcp.conn.connection->read->handler  = _reqtcp_on_read;

    ngx_add_timer(ctx->reqtcp.conn.connection->write, ctx->tmout_conn);
    ngx_add_timer(ctx->reqtcp.conn.connection->read,  ctx->tmout_conn);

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
        _reqtcp_on_write(ctx->reqtcp.conn.connection->write);
    }
    return NGX_OK;
}

static ngx_int_t
_reqtcp_ssl_init(reqmng_ctx_t *ctx)
{
    ngx_connection_t  *c = ctx->reqtcp.conn.connection;

    if (ngx_ssl_create_connection(ctx->ssl, c,
                                  NGX_SSL_BUFFER | NGX_SSL_CLIENT) != NGX_OK)  {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0,
                      "_reqtcp_ssl_init:: ngx_ssl_create_connection failed");
        return NGX_ERROR;
    }
    if (ctx->addr->name.len > 0) {
        if (SSL_set_tlsext_host_name(c->ssl->connection,
                                     (char *) ctx->addr->name.data) == 0) {
            ngx_ssl_error(NGX_LOG_ERR, ctx->log, 0,
                          "_reqtcp_ssl_init:: SNI check on \"%V\" was failed", &ctx->addr->name);
            return NGX_ERROR;
        }
    }
    ngx_int_t rc = ngx_ssl_handshake(c);

    if (rc == NGX_AGAIN) {
        c->ssl->handler = _reqtcp_ssl_handshake_on_complete;
        return NGX_OK;

    } else if (rc != NGX_OK) {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0,
                      "_reqtcp_ssl_init:: handshake failed with %V", ctx->reqtcp.conn.name);
        return NGX_ERROR;
    } else {
        _reqtcp_ssl_handshake_on_complete(c);
        return NGX_OK;
    }
}

static void
_reqtcp_ssl_handshake_on_complete(ngx_connection_t *c)
{
    reqmng_ctx_t *ctx = c->data;

    if (!c->ssl->handshaked) {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0,
                      "_reqtcp_ssl_handshake_on_complete:: failed with %V", ctx->reqtcp.conn.name);
        _reqtcp_finalize(ctx, NGX_ERROR);
        return;
    }

    c->write->handler = _reqtcp_on_write;
    c->read->handler  = _reqtcp_on_read;

    if (c->write->timer_set) {
        ngx_del_timer(c->write);
    }
    ngx_add_timer(c->write, ctx->tmout_write);

    _reqtcp_on_write(c->write);
}

static void
_reqtcp_on_write(ngx_event_t  *wev)
{
    ngx_connection_t *c   = wev->data;
    reqmng_ctx_t     *ctx = c->data;

    if (wev->timedout) {
        ngx_log_error(NGX_LOG_ERR, wev->log, NGX_ETIMEDOUT,
                      "_reqtcp_on_write:: connect/send timeout to %V", ctx->reqtcp.conn.name);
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

    ssize_t size = ctx->reqtcp.send_data->last - ctx->reqtcp.send_data->pos;
    ssize_t sent = c->send(c, ctx->reqtcp.send_data->pos, size);

    if (sent == NGX_ERROR) {
        _reqtcp_finalize(ctx, NGX_ERROR);
        return;
    }
    if (sent > 0) {
        ctx->reqtcp.send_data->pos += sent;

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
        ngx_add_timer(wev, ctx->tmout_write);
    }

    if (ngx_handle_write_event(wev, 0) != NGX_OK) {
        _reqtcp_finalize(ctx, NGX_ERROR);
    }
}

static void
_reqtcp_on_read(ngx_event_t  *rev)
{
    ngx_connection_t  *c = rev->data;
    reqmng_ctx_t      *ctx = c->data;

    if (rev->timedout) {
        ngx_log_error(NGX_LOG_ERR, rev->log, NGX_ETIMEDOUT,
                      "_reqtcp_on_read:: read timeout from %V", ctx->reqtcp.conn.name);
        _reqtcp_finalize(ctx, NGX_ETIMEDOUT);
        return;
    }

    for ( ;; ) {
        if (!ctx->reqtcp.recv_data || ctx->reqtcp.recv_data->last == ctx->reqtcp.recv_data->end) {
            if (_reqtcp_rd_resize(ctx) != NGX_OK) {
                _reqtcp_finalize(ctx, NGX_ERROR);
                return;
            }
        }
        ssize_t size = ctx->reqtcp.recv_data->end - ctx->reqtcp.recv_data->last;
        ssize_t recv = c->recv(c, ctx->reqtcp.recv_data->last, size);

        if (recv > 0) {
            ctx->reqtcp.recv_data->last += recv;
            continue;
        }

        if (recv == NGX_AGAIN) {
            if (ngx_handle_read_event(rev, 0) != NGX_OK) {
                _reqtcp_finalize(ctx, NGX_ERROR);
            }
            return;
        }

        if (recv == 0) {
            size_t len = (ctx->reqtcp.recv_data) ? (ctx->reqtcp.recv_data->last - ctx->reqtcp.recv_data->pos) : 0;
            _reqtcp_finalize(ctx, len > 0 ? NGX_OK : NGX_ERROR);
            return;
        }

        _reqtcp_finalize(ctx, NGX_ERROR);
        return;
    }
}

static ngx_int_t
_reqtcp_rd_resize(reqmng_ctx_t *ctx)
{
    if (ctx->reqtcp.recv_data == NULL) {
        if ((ctx->reqtcp.recv_data = ngx_create_temp_buf(ctx->reqtcp.pool, REQTCP_DATA_INIT_SIZE)) == NULL) {
            ngx_log_error(NGX_LOG_ERR, ngx_cycle->log, 0,
                          "_reqtcp_rd_resize:: can't create temporary buffer");
            return NGX_ERROR;
        }
        return NGX_OK;
    }
    size_t new_size = (ctx->reqtcp.recv_data->end - ctx->reqtcp.recv_data->start) * 2;

    if (new_size > REQTCP_DATA_MAX_SIZE) {
        ngx_log_error(NGX_LOG_ERR, ngx_cycle->log, 0,
                      "_reqtcp_rd_resize:: response too large (>%uz)",
                      (size_t) REQTCP_DATA_MAX_SIZE);
        return NGX_ERROR;
    }

    ngx_buf_t *new_buf = ngx_create_temp_buf(ctx->reqtcp.pool, new_size);
    if (new_buf == NULL) {
        ngx_log_error(NGX_LOG_ERR, ngx_cycle->log, 0,
                      "_reqtcp_rd_resize:: can't create temporary buffer");
        return NGX_ERROR;
    }
    if (ctx->reqtcp.recv_data->last > ctx->reqtcp.recv_data->pos) {
        new_buf->last = ngx_cpymem(new_buf->pos, ctx->reqtcp.recv_data->pos,
                                   ctx->reqtcp.recv_data->last - ctx->reqtcp.recv_data->pos);
    }

    ctx->reqtcp.recv_data = new_buf;
    return NGX_OK;
}

static void
_reqtcp_finalize(reqmng_ctx_t *ctx, ngx_int_t rc)
{
    if (!ctx) {
        return;
    }
    ctx->reqtcp.result = rc;
    if ((ctx->reqtcp.result == NGX_OK) &&
        (!ctx->reqtcp.recv_data || (ctx->reqtcp.recv_data->last == ctx->reqtcp.recv_data->pos))) {
        ctx->reqtcp.result = NGX_DECLINED;
    }
    if (ctx->reqtcp.conn.connection) {
        ngx_close_connection(ctx->reqtcp.conn.connection);
        ctx->reqtcp.conn.connection = NULL;
    }
    if (ctx->reqtcp.on_complete) {
        ctx->reqtcp.on_complete(ctx);
    }
    if (ctx->reqtcp.pool) {
        ngx_destroy_pool(ctx->reqtcp.pool);
    }
}

/* ================ Common Management ================== */

static size_t
_reqmng_tcp_generate(reqmng_ctx_t *ctx, u_char *data, size_t size)
{
    const char *req_data = "TCP Request";
    if (data && size) {
        (void) ngx_cpymem(data, req_data, ngx_min(ngx_strlen(req_data), size));
        return ngx_min(ngx_strlen(req_data), size);
    }
    return ngx_strlen(req_data);
}

static size_t
_reqmng_http_generate(reqmng_ctx_t *ctx, u_char *data, size_t size)
{
    const char *req_data = ""
        "GET /api/health HTTP/1.1"                  "\r\n"
        "Host: 127.0.0.1"                           "\r\n"
        "User-Agent: nginx-o3-healthcheck"          "\r\n"
        "Connection: close"                         "\r\n\r\n";
    if (data && size) {
        (void) ngx_cpymem(data, req_data, ngx_min(ngx_strlen(req_data), size));
        return ngx_min(ngx_strlen(req_data), size);
    }
    return ngx_strlen(req_data);
}

static size_t
_reqmng_grpc_generate(reqmng_ctx_t *ctx, u_char *data, size_t size)
{
    const char *req_data = ""
        "HEADERS frame"                         "\n"
        ":method: POST"                         "\n"
        ":scheme: http"                         "\n"
        ":path: /grpc.health.v1.Health/Check"   "\n"
        ":authority: backend.example.com:50051" "\n"
        "content-type: application/grpc"        "\n"
        "te: trailers"                          "\n"
        "user-agent: nginx-healthcheck"         "\n"
        "\n"
        "DATA frame"                            "\n"
        "00 00 00 00 00"                        "\n";
    if (data && size) {
        (void) ngx_cpymem(data, req_data, ngx_min(ngx_strlen(req_data), size));
        return ngx_min(ngx_strlen(req_data), size);
    }
    return ngx_strlen(req_data);
}

static void
_reqmng_tcp_on_complete(reqmng_ctx_t *ctx)
{
    if (ctx->reqtcp.result == NGX_OK && ctx->reqtcp.recv_data) {
        size_t len = ctx->reqtcp.recv_data->last - ctx->reqtcp.recv_data->pos;

        ngx_log_error(NGX_LOG_ERR, ctx->log, 0, "_reqmng_tcp_on_complete:: %V -> %uz bytes: \"%*s\"",
                      &ctx->addr->name, len, len, ctx->reqtcp.recv_data->pos);
    } else {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0, "_reqmng_tcp_on_complete:: %V failed, result=%i",
                      &ctx->addr->name, ctx->reqtcp.result);
    }
}

static void
_reqmng_http_on_complete(reqmng_ctx_t *ctx)
{
    ngx_buf_t *buf = ctx->reqtcp.recv_data;

    if (ctx->reqtcp.result == NGX_OK) {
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
        }
    } else {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0, "_reqmng_http_on_complete:: %V failed, result=%i",
                      &ctx->addr->name, ctx->reqtcp.result);
    }
}

static void
_reqmng_grpc_on_complete(reqmng_ctx_t *ctx)
{
    if (ctx->reqtcp.result == NGX_OK && ctx->reqtcp.recv_data) {
        size_t len = ctx->reqtcp.recv_data->last - ctx->reqtcp.recv_data->pos;

        ngx_log_error(NGX_LOG_ERR, ctx->log, 0, "_reqmng_grpc_on_complete:: %V -> %uz bytes: \"%*s\"",
                      &ctx->addr->name, len, len, ctx->reqtcp.recv_data->pos);
    } else {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0, "_reqmng_grpc_on_complete:: %V failed, result=%i",
                      &ctx->addr->name, ctx->reqtcp.result);
    }
}

static void
_reqmng_tcp_on_time(ngx_event_t *tev)
{
    reqmng_ctx_t *ctx = tev->data;

    if ((ctx->reqtcp.pool = ngx_create_pool(REQTCP_DATA_INIT_SIZE * 2, ctx->log)) == NULL) {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0,
                      "_reqmng_tcp_on_time:: can't create connection memory pool");
        goto next_timer;
    }
    size_t send_size = ctx->req_generator(ctx, NULL, 0);
    if (!send_size) {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0, "_reqmng_tcp_on_time:: can't generate request");
        goto next_timer;
    }
    if ((ctx->reqtcp.send_data = ngx_create_temp_buf(ctx->reqtcp.pool, send_size)) == NULL) {
        ngx_log_error(NGX_LOG_ERR, ctx->log, 0,
                      "_reqmng_tcp_on_time:: can't create temporary buffer");
        _reqtcp_finalize(ctx, NGX_ERROR);
        goto next_timer;
    }
    ctx->reqtcp.send_data->last = ctx->reqtcp.send_data->pos +
                                  ctx->req_generator(ctx, ctx->reqtcp.send_data->pos, send_size);
    _reqtcp_start(ctx);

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
        .handler = _reqmng_tcp_on_time,
        .data    = *reqmng
    };

    switch ((*reqmng)->proto_type) {
        case NGX_HEALTHCHECK_PROTO_TCP:
        case NGX_HEALTHCHECK_PROTO_TLS:
            (*reqmng)->ssl = (*reqmng)->proto_type == NGX_HEALTHCHECK_PROTO_TCP ? NULL : (*reqmng)->ssl;
            (*reqmng)->proto_type = NGX_HEALTHCHECK_PROTO_TCP;
            (*reqmng)->req_generator = _reqmng_tcp_generate;
            (*reqmng)->reqtcp.on_complete = _reqmng_tcp_on_complete;
            break;
        case NGX_HEALTHCHECK_PROTO_HTTP:
        case NGX_HEALTHCHECK_PROTO_HTTPS:
            (*reqmng)->ssl = (*reqmng)->proto_type == NGX_HEALTHCHECK_PROTO_HTTP ? NULL : (*reqmng)->ssl;
            (*reqmng)->proto_type = NGX_HEALTHCHECK_PROTO_HTTP;
            (*reqmng)->req_generator = _reqmng_http_generate;
            (*reqmng)->reqtcp.on_complete = _reqmng_http_on_complete;
            break;
        case NGX_HEALTHCHECK_PROTO_GRPC:
        case NGX_HEALTHCHECK_PROTO_GRPCS:
            (*reqmng)->ssl = (*reqmng)->proto_type == NGX_HEALTHCHECK_PROTO_GRPC ? NULL : (*reqmng)->ssl;
            (*reqmng)->proto_type = NGX_HEALTHCHECK_PROTO_GRPC;
            (*reqmng)->req_generator = _reqmng_grpc_generate;
            (*reqmng)->reqtcp.on_complete = _reqmng_grpc_on_complete;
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


