#ifndef NGX_HEALTHCHECK_REQUESTS_H
#define NGX_HEALTHCHECK_REQUESTS_H

#include "ngx_healthcheck_conf.h"

#define NGX_HEALTHCHECK_REQMNG_RESUME_Q      0  /* quit    */
#define NGX_HEALTHCHECK_REQMNG_RESUME_W      1  /* wait    */
#define NGX_HEALTHCHECK_REQMNG_RESUME_R      2  /* request */

typedef struct ngx_healthcheck_reqmng_s ngx_healthcheck_reqmng_t;

typedef struct ngx_healthcheck_reqmng_info_s {
    ngx_uint_t                module_type;
    ngx_uint_t                proto_type;
    ngx_addr_t               *addr;
    ngx_healthcheck_reqmng_t *reqmng;
    ngx_int_t                 result;
    void                     *u_data;
} ngx_healthcheck_reqmng_info_t;

typedef ngx_int_t (*ngx_healthcheck_reqmng_on_complete_f) (ngx_healthcheck_reqmng_info_t *info);

typedef struct ngx_healthcheck_reqmng_conf_s {
    ngx_uint_t                            module_type;
    ngx_uint_t                            proto_type;
    ngx_addr_t                           *addr;
    ngx_cycle_t                          *cycle;
    ngx_ssl_t                            *ssl;
    ngx_healthcheck_reqmng_on_complete_f  on_complete;
    void                                 *u_data;
} ngx_healthcheck_reqmng_conf_t;

ngx_int_t ngx_healthcheck_reqmng_init(ngx_healthcheck_reqmng_t **reqmng, ngx_healthcheck_reqmng_conf_t *conf);

ngx_int_t ngx_healthcheck_reqmng_destroy(ngx_healthcheck_reqmng_t *reqmng);

#endif
