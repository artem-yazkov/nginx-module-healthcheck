//ngx_inet_get_port(struct sockaddr *sa);

#include "ngx_healthcheck_requests.h"


#define TARGET_IP          "127.0.0.1"
#define TARGET_PORT        9090
#define TARGET_HOST        "service.local"
#define NETWORK_TIMEOUT_MS 200
#define PAYLOAD_TEXT       "hello, server"

typedef struct {
    ngx_peer_connection_t   peer;
    ngx_buf_t              *send_buf;
    u_char                  recv_buf[1024];
    size_t                  recv_len;
} ngx_http_tcp_ctx_t;


struct ngx_healthcheck_reqmng_s {
    ngx_healthcheck_reqmng_conf_t conf;
    ngx_event_t                   timer_wait;
    ngx_peer_connection_t         conn;
    ngx_pool_t                   *conn_pool;
    ngx_buf_t                    *send_buf;
    ngx_buf_t                    *recv_buf;
};

static void
_hc_req_stream_close(ngx_healthcheck_reqmng_t *reqmng)
{
    if (reqmng->conn.connection) {
        ngx_close_connection(reqmng->conn.connection);
    }
}

static void
_hc_req_stream_read_handler(ngx_event_t *rev)
{
    ngx_connection_t          *conn   = rev->data;
    ngx_healthcheck_reqmng_t  *reqmng = conn->data;
    u_char                     buf[1024] = { 0 };

    if (rev->timedout) {
        ngx_log_error(NGX_LOG_ERR, conn->log, NGX_ETIMEDOUT,
                      "healthcheck connection write timed out");
        _hc_req_stream_close(reqmng);
        return;
    }

    ssize_t rrecv = conn->recv(conn, buf, sizeof(buf) - 1);
    if (rrecv > 0) {
        buf[rrecv] = '\0';
        ngx_log_error(NGX_LOG_ERR, reqmng->conf.cycle->log, 0, "ngx_http_tcp_read_handler:: recv: %z bytes -> \"%s\"", rrecv, (char *)buf);
    } else if (rrecv == 0) {
        _hc_req_stream_close(reqmng);
        return;
    } else {
        _hc_req_stream_close(reqmng);
        return;
    }
}

static void
_hc_req_stream_write_handler(ngx_event_t *wev)
{
    ngx_connection_t          *conn   = wev->data;
    ngx_healthcheck_reqmng_t  *reqmng = conn->data;
    if (wev->timedout) {
        ngx_log_error(NGX_LOG_ERR, conn->log, NGX_ETIMEDOUT,
                      "healthcheck connection write timed out");
        _hc_req_stream_close(reqmng);
        return;
    }

    if (!wev->ready) {
        int       eval;
        socklen_t elen = sizeof(eval);
        if (getsockopt(conn->fd, SOL_SOCKET, SO_ERROR, &eval, &elen) < 0) {
            eval = ngx_errno;
        }
        if (eval) {
            ngx_log_error(NGX_LOG_ERR, conn->log, eval, "healthcheck raw socket error");
            _hc_req_stream_close(reqmng);
            return;
        }
        return;
    }

    ssize_t rsend = conn->send(conn, (u_char *) "hello, my friend", sizeof("hello, my friend") - 1);
    ngx_log_error(NGX_LOG_ERR, reqmng->conf.cycle->log, 0, "_hc_req_stream_write_handler:: write %z bytes", rsend);

    if (ngx_del_event(conn->write, NGX_WRITE_EVENT, NGX_CLOSE_EVENT) != NGX_OK) {
        _hc_req_stream_close(reqmng);
        return;
    }

    if (conn->read->ready) {
        _hc_req_stream_read_handler(conn->read);
    }
}

static ngx_int_t
_hc_req_stream_connect(ngx_healthcheck_reqmng_t *reqmng)
{
    if (ngx_exiting || ngx_terminate) {
        return NGX_OK;
    }

    reqmng->conn_pool = ngx_create_pool(4096, reqmng->conf.cycle->log);
    if (!reqmng->conn_pool) {
        ngx_log_error(NGX_LOG_ERR, reqmng->conf.cycle->log, 0, "can't create memory pool");
        return NGX_ERROR;
    }
    reqmng->conn = (ngx_peer_connection_t) {
        .sockaddr  = reqmng->conf.addr->sockaddr,
        .socklen   = reqmng->conf.addr->socklen,
        .get       = ngx_event_get_peer,
        .log       = reqmng->conf.cycle->log,
        .log_error = NGX_ERROR_ERR
    };
    ngx_int_t rc = ngx_event_connect_peer(&reqmng->conn);

    if (rc == NGX_ERROR || rc == NGX_BUSY || rc == NGX_DECLINED) {
        ngx_log_error(NGX_LOG_ERR, reqmng->conn.log, 0, "can't establisch tcp connection");
        _hc_req_stream_close(reqmng);
        return NGX_ERROR;
    }
    reqmng->conn.connection->data = reqmng;
    reqmng->conn.connection->pool = reqmng->conn_pool;
    reqmng->conn.connection->log  = reqmng->conf.cycle->log;
    reqmng->conn.connection->read->handler = _hc_req_stream_read_handler;
    reqmng->conn.connection->write->handler = _hc_req_stream_write_handler;

    if (rc == NGX_OK) {
        _hc_req_stream_write_handler(reqmng->conn.connection->write);
    }

    return NGX_OK;
}

/*static */void
_hc_wait_handler(ngx_event_t *tev)
{
    ngx_healthcheck_reqmng_t *reqmng = tev->data;

    _hc_req_stream_connect(reqmng);
}


#if 0
static void ngx_http_tcp_write_handler(ngx_event_t *wev);
static void ngx_http_tcp_read_handler(ngx_event_t *rev);
static void ngx_http_tcp_cleanup(ngx_http_tcp_ctx_t *ctx);

static void
_hc_timer_wait(ngx_event_t *ev)
{
    ngx_healthcheck_reqmng_t *reqmng = ev->data;
    ngx_int_t            rc;
    struct sockaddr_in  *sin;
    ngx_http_tcp_ctx_t  *ctx;

    if (ngx_exiting || ngx_terminate) {
        return;
    }

    /* Выделяем память под контекст */
    ctx = ngx_pcalloc(reqmng->conf.cycle->pool, sizeof(ngx_http_tcp_ctx_t));
    if (ctx == NULL) {
        return;
    }

    /* Формируем IPv4 адрес */
    sin = ngx_pcalloc(reqmng->conf.cycle->pool, sizeof(struct sockaddr_in));
    if (sin == NULL) {
        return;
    }
    sin->sin_family = AF_INET;
    sin->sin_port = htons(TARGET_PORT);
    sin->sin_addr.s_addr = inet_addr(TARGET_IP);

    /* Инициализируем структуру пира */
    ctx->peer.sockaddr = (struct sockaddr *) sin;
    ctx->peer.socklen  = sizeof(struct sockaddr_in);
    ctx->peer.get      = ngx_event_get_peer;
    ctx->peer.log      = reqmng->conf.cycle->log;
    ctx->peer.log_error = NGX_ERROR_ERR;

    /* Асинхронный connect */
    rc = ngx_event_connect_peer(&ctx->peer);

    if (rc == NGX_ERROR || rc == NGX_BUSY || rc == NGX_DECLINED) {
        ngx_log_error(NGX_LOG_ERR, ctx->peer.log, 0, "simple_tcp: can't establisch tcp connection");
        ngx_http_tcp_cleanup(ctx);
        return;
    }

    ctx->peer.connection->data = ctx;
    ctx->peer.connection->pool = reqmng->conf.cycle->pool;
    ctx->peer.connection->log  = reqmng->conf.cycle->log;
    ctx->peer.connection->write->handler = ngx_http_tcp_write_handler;
    ctx->peer.connection->read->handler = ngx_http_tcp_read_handler;

    /* Ограничиваем общее время на коннект и отправку лимитом в 200 мс */
    ngx_add_timer(ctx->peer.connection->write, NETWORK_TIMEOUT_MS);

    ngx_log_error(NGX_LOG_ERR, ctx->peer.log, 0, "_hc_timer_wait: after add timer");


    /* Если сокет открылся мгновенно, сразу переходим к отправке */
    if (rc == NGX_OK) {
        ngx_log_error(NGX_LOG_ERR, ctx->peer.log, 0, "_hc_timer_wait:: call write handler immediately");
        ngx_http_tcp_write_handler(ctx->peer.connection->write);
    }
    ngx_log_error(NGX_LOG_ERR, ctx->peer.log, 0, "_hc_timer_wait:: end");

    return;
}


static void
ngx_http_tcp_write_handler(ngx_event_t *wev)
{
    ngx_connection_t    *c = wev->data;
    ngx_http_tcp_ctx_t  *ctx = c->data;
    ssize_t              n;
    int                  err;
    socklen_t            len;

    ngx_log_error(NGX_LOG_ERR, ctx->peer.log, 0, "ngx_http_tcp_write_handler:: start");

    /* 1. Контроль таймаута */
    if (wev->timedout) {
        ngx_log_error(NGX_LOG_ERR, c->log, NGX_ETIMEDOUT,
                      "simple_tcp: таймаут подключения/записи (200 мс истекли)");
        ngx_http_tcp_cleanup(ctx);
        return;
    }

    /* 2. Защита от alert 115: ждем, пока ОС подтвердит готовность сокета */
    if (!wev->ready) {
        len = sizeof(int);
        if (getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0) {
            err = ngx_errno;
        }

        if (err) {
            ngx_log_error(NGX_LOG_ERR, c->log, err, "simple_tcp: ошибка подключения на уровне ядра ОС");
            ngx_http_tcp_cleanup(ctx);
            return;
        }

        /* Хэндшейк TCP еще в пути, выходим и ждем следующего пинка от epoll */
        return;
    }

    ngx_log_error(NGX_LOG_ERR, ctx->peer.log, 0, "ngx_http_tcp_write_handler:: socket is ready");

    /* 3. Подготовка буфера отправки с сырым текстом */
    if (ctx->send_buf == NULL) {
        ctx->send_buf = ngx_create_temp_buf(c->pool, sizeof(PAYLOAD_TEXT));
        if (ctx->send_buf == NULL) {
            ngx_http_tcp_cleanup(ctx);
            return;
        }
        ctx->send_buf->last = ngx_cpymem(ctx->send_buf->pos, PAYLOAD_TEXT, sizeof(PAYLOAD_TEXT) - 1);
    }

    /* 4. Отправка данных в гарантированно готовый сокет */
    ngx_log_error(NGX_LOG_ERR, ctx->peer.log, 0, "ngx_http_tcp_write_handler:: before send");
    n = c->send(c, ctx->send_buf->pos, ctx->send_buf->last - ctx->send_buf->pos);
    ngx_log_error(NGX_LOG_ERR, ctx->peer.log, 0, "ngx_http_tcp_write_handler:: after send");

    if (n == NGX_ERROR) {
        if (ngx_errno == NGX_AGAIN) {
            return; /* Сетевой буфер ОС переполнен, ждем готовности */
        }
        ngx_http_tcp_cleanup(ctx);
        return;
    }

    if (n > 0) {
        ctx->send_buf->pos += n;
    }

    /* 5. Если все байты "hello, server" успешно улетели */
    if (ctx->send_buf->pos == ctx->send_buf->last) {

        ngx_del_timer(c->write);

        /* Жестко вырезаем событие записи из epoll, предотвращая повторные вызовы */
        if (ngx_del_event(c->write, NGX_WRITE_EVENT, NGX_CLOSE_EVENT) != NGX_OK) {
            ngx_http_tcp_cleanup(ctx);
            return;
        }

        /* Переключаем сокет в режим ожидания ответа по чтению */
        c->read->handler = ngx_http_tcp_read_handler;
        /* Даем серверу еще до 200 мс на то, чтобы прислать TCP-ответ */
        ngx_add_timer(c->read, NETWORK_TIMEOUT_MS);

        if (c->read->ready) {
            ngx_http_tcp_read_handler(c->read);
        }
    }
}

/* Обработчик чтения сырого TCP ответа */
static void
ngx_http_tcp_read_handler(ngx_event_t *rev)
{
    ngx_connection_t    *c = rev->data;
    ngx_http_tcp_ctx_t  *ctx = c->data;
    ssize_t              n;

    ngx_log_error(NGX_LOG_ERR, ctx->peer.log, 0, "ngx_http_tcp_read_handler:: start");

    /* Контроль таймаута на чтение */
    if (rev->timedout) {
        ngx_log_error(NGX_LOG_ERR, c->log, NGX_ETIMEDOUT,
                      "simple_tcp: таймаут ожидания TCP-ответа (200 мс истекли)");
        ngx_http_tcp_cleanup(ctx);
        return;
    }

    /* Читаем входящие байты в буфер */
    n = c->recv(c, ctx->recv_buf + ctx->recv_len, sizeof(ctx->recv_buf) - ctx->recv_len - 1);
    ngx_log_error(NGX_LOG_ERR, ctx->peer.log, 0, "ngx_http_tcp_read_handler:: recv: %z", n);

    if (n == NGX_ERROR) {
        ngx_http_tcp_cleanup(ctx);
        return;
    }

    if (n > 0) {
        ctx->recv_len += n;
        /* Если место в буфере еще есть, продолжаем ждать данные от сервера */
        if (ctx->recv_len < sizeof(ctx->recv_buf) - 1) {
            return;
        }
    }

    /* n == 0 означает, что сервер закончил передачу данных и закрыл сокет со своей стороны */
    ctx->recv_buf[ctx->recv_len] = '\0';

    /* Выводим полученные сырые данные в системный лог Nginx */
    ngx_log_error(NGX_LOG_WARN, c->log, 0,
                  "simple_tcp: response: \"%s\" (%z)", ctx->recv_buf, ctx->recv_len);

    /* Закрываем соединение */
    ngx_http_tcp_cleanup(ctx);
}

/* Функция закрытия сокета и очистки контекста */
static void
ngx_http_tcp_cleanup(ngx_http_tcp_ctx_t *ctx)
{
    if (ctx->peer.connection) {
        ngx_close_connection(ctx->peer.connection);
    }
}

#endif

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
        .handler = _hc_wait_handler,
        .data    = *reqmng
    };
    ngx_add_timer(&(*reqmng)->timer_wait, 2000);

    return NGX_OK;
}

ngx_int_t
ngx_healthcheck_reqmng_destroy(ngx_healthcheck_reqmng_t *reqmng)
{
    return NGX_OK;
}
