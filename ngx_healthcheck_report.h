#ifndef NGX_HEALTHCHECK_REQUESTS_H
#define NGX_HEALTHCHECK_REQUESTS_H

#include "ngx_healthcheck_conf.h"

void
ngx_http_shm_report(ngx_stream_session_t *s);

void
ngx_stream_shm_report(ngx_stream_session_t *s);

#endif
