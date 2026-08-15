#ifndef NGX_HEALTHCHECK_REPORT_H
#define NGX_HEALTHCHECK_REPORT_H

#include <ngx_config.h>
#include <ngx_core.h>
#include <ngx_http.h>
#include <ngx_stream.h>

ngx_int_t ngx_http_shm_report(ngx_http_request_t *r);
void      ngx_stream_shm_report(ngx_stream_session_t *s);

#endif
