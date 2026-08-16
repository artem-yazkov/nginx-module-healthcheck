#include "ngx_healthcheck_report.h"
#include "ngx_healthcheck_conf.h"
#include "ngx_healthcheck_shm.h"

extern ngx_module_t ngx_http_healthcheck_module;
extern ngx_module_t ngx_stream_healthcheck_module;

extern ngx_uint_t   ngx_http_generation;
extern ngx_uint_t   ngx_stream_generation;

ngx_int_t
ngx_http_shm_report(ngx_http_request_t *r)
{
    ngx_int_t                    rc;
    ngx_buf_t                   *b;
    ngx_chain_t                  out;
    ngx_healthcheck_http_main_t *hmc;
    size_t                       len;
    static const size_t          bufsize = 64 * 1024;
    static const char            not_cfg[] = "healthcheck shm: not configured\n";
    static const char            empty[]   = "healthcheck shm: empty\n";

    if (r->method != NGX_HTTP_GET && r->method != NGX_HTTP_HEAD) {
        return NGX_HTTP_NOT_ALLOWED;
    }

    rc = ngx_http_discard_request_body(r);
    if (rc != NGX_OK) {
        return rc;
    }

    hmc = ngx_http_get_module_main_conf(r, ngx_http_healthcheck_module);

    b = ngx_create_temp_buf(r->pool, bufsize);
    if (b == NULL) {
        return NGX_HTTP_INTERNAL_SERVER_ERROR;
    }

    if (hmc == NULL || hmc->shm == NULL) {
        len = sizeof(not_cfg) - 1;
        ngx_memcpy(b->pos, not_cfg, len);
    } else {
        len = ngx_hc_shm_report(hmc->shm, b->pos, bufsize, ngx_http_generation);
        if (len == 0) {
            len = sizeof(empty) - 1;
            ngx_memcpy(b->pos, empty, len);
        }
    }

    b->last = b->pos + len;
    b->last_buf = (r == r->main) ? 1 : 0;
    b->last_in_chain = 1;

    r->headers_out.status = NGX_HTTP_OK;
    r->headers_out.content_length_n = (off_t) len;
    ngx_str_set(&r->headers_out.content_type, "text/plain");
    r->headers_out.content_type_len = sizeof("text/plain") - 1;
    r->headers_out.content_type_lowcase = NULL;

    rc = ngx_http_send_header(r);
    if (rc == NGX_ERROR || rc > NGX_OK || r->header_only) {
        return rc;
    }

    out.buf = b;
    out.next = NULL;

    return ngx_http_output_filter(r, &out);
}

void
ngx_stream_shm_report(ngx_stream_session_t *s)
{
    ngx_connection_t              *c;
    ngx_buf_t                     *b;
    ngx_chain_t                    out;
    ngx_healthcheck_stream_main_t *hmc;
    size_t                         len;
    /* fixed size: enough for thousands of peers; truncation is handled */
    static const size_t            bufsize = 64 * 1024;
    static const char              not_cfg[] = "healthcheck shm: not configured\n";
    static const char              empty[]   = "healthcheck shm: empty\n";

    c = s->connection;

    hmc = ngx_stream_get_module_main_conf(s, ngx_stream_healthcheck_module);

    b = ngx_create_temp_buf(c->pool, bufsize);
    if (b == NULL) {
        ngx_stream_finalize_session(s, NGX_STREAM_INTERNAL_SERVER_ERROR);
        return;
    }

    if (hmc == NULL || hmc->shm == NULL) {
        len = sizeof(not_cfg) - 1;
        ngx_memcpy(b->pos, not_cfg, len);
    } else {
        len = ngx_hc_shm_report(hmc->shm, b->pos, bufsize, ngx_stream_generation);
        if (len == 0) {
            len = sizeof(empty) - 1;
            ngx_memcpy(b->pos, empty, len);
        }
    }

    b->last = b->pos + len;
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
