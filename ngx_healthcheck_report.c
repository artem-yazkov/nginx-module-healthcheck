#include "ngx_healthcheck_report.h"

void
ngx_http_shm_report(ngx_stream_session_t *s)
{

}

void
ngx_stream_shm_report(ngx_stream_session_t *s)
{
    ngx_connection_t  *c;
    ngx_buf_t         *b;
    ngx_chain_t        out;

    c = s->connection;
    b = ngx_create_temp_buf(c->pool, sizeof("hello world\n") - 1);
    if (b == NULL) {
        ngx_stream_finalize_session(s, NGX_STREAM_INTERNAL_SERVER_ERROR);
        return;
    }

    b->last = ngx_cpymem(b->pos, "hello world\n", sizeof("hello world\n") - 1);
    b->last_buf = 1;
    b->flush = 1;

    out.buf = b;
    out.next = NULL;

    if (ngx_stream_top_filter(s, &out, 1) == NGX_ERROR) {
        ngx_stream_finalize_session(s, NGX_STREAM_INTERNAL_SERVER_ERROR);
        return;
    }
    ngx_stream_finalize_session(s, NGX_OK);
}
