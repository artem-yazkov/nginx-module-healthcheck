#ifndef NGX_HEALTHCHECK_REQUESTS_H
#define NGX_HEALTHCHECK_REQUESTS_H

#include "ngx_healthcheck_conf.h"

typedef struct ngx_healthcheck_reqmng_s ngx_healthcheck_reqmng_t;

typedef struct ngx_healthcheck_reqmng_info_s {
    ngx_uint_t                module_type;
    ngx_uint_t                proto_type;

    struct sockaddr          *sockaddr;
    socklen_t                 socklen;
    ngx_str_t                *conn_name;

    ngx_healthcheck_reqmng_t *reqmng;
    ngx_int_t                 result;
    ngx_msec_t                rt_msec;      /* NGX_HC_RT_NONE if not measured */

    void                     *u_data_ctx;
    void                     *u_data_pool;
    void                     *u_data;
} ngx_healthcheck_reqmng_info_t;

typedef void (*ngx_healthcheck_reqmng_on_complete_f) (ngx_healthcheck_reqmng_info_t *info);

typedef struct ngx_healthcheck_reqmng_request_s {
    ngx_uint_t                            module_type;
    ngx_cycle_t                          *cycle;
    ngx_ssl_t                            *ssl;

    ngx_healthcheck_http_hc_t            *hc_http;
    ngx_healthcheck_stream_hc_t          *hc_stream;
    struct sockaddr                      *sockaddr;
    socklen_t                             socklen;

    ngx_healthcheck_reqmng_on_complete_f  on_complete;
    void                                 *u_data_ctx;
    void                                 *u_data_pool;
    void                                 *u_data;

    /* snapshot + slot from ngx_hc_run_t.epoch (process-local) */
    ngx_uint_t                            zone_epoch;
    ngx_uint_t                           *zone_epoch_slot;
} ngx_healthcheck_reqmng_request_t;

ngx_int_t ngx_healthcheck_reqmng_sent(ngx_healthcheck_reqmng_t        **reqmng,
                                      ngx_healthcheck_reqmng_request_t *request);

/* force-finish probes for this epoch slot (call after ngx_hc_stop_run) */
void ngx_healthcheck_reqmng_cancel_all(ngx_uint_t *epoch_slot);

#endif
