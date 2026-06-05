#include "ngx_healthcheck_conf.h"
#include "ngx_healthcheck_requests.h"



ngx_module_t ngx_http_healthcheck_module;
ngx_module_t ngx_stream_healthcheck_module;

/* ==================== HTTP MODULE CALLBACKS ==================== */

static ngx_int_t
ngx_http_healthcheck_init_master(ngx_log_t *log)
{
    return NGX_OK;
}

static ngx_int_t
ngx_http_healthcheck_init_module(ngx_cycle_t *cycle)
{
    return NGX_OK;
}

static ngx_int_t
ngx_http_healthcheck_init_process(ngx_cycle_t *cycle)
{
    ngx_healthcheck_http_main_t *mc = ngx_http_cycle_get_module_main_conf(cycle, ngx_http_healthcheck_module);

    if (ngx_ssl_create(&mc->ssl, NGX_SSL_TLSv1_2 | NGX_SSL_TLSv1_3, NULL) != NGX_OK) {
        ngx_log_error(NGX_LOG_EMERG, cycle->log, 0, "ngx_http_healthcheck_init_process:: ngx_ssl_create() failed");
        return NGX_ERROR;
    }
    SSL_CTX_set_verify(mc->ssl.ctx, SSL_VERIFY_NONE, NULL);


    ngx_int_t rr = ngx_array_init(&mc->reqmngs, cycle->pool, 16, sizeof(ngx_healthcheck_reqmng_t *));
    if (rr != NGX_OK) {
        ngx_log_error(NGX_LOG_EMERG, cycle->log, 0, "ngx_array_init failed");
        return NGX_ERROR;
    }

    if ((reqmng_conf.addr = ngx_pcalloc(cycle->pool, sizeof(ngx_addr_t))) == NULL) {
        ngx_log_error(NGX_LOG_ERR, cycle->log, 0,
                      "ngx_http_healthcheck_init_process:: can't allocate addr structure on cycle pool");
        return NGX_ERROR;
    }
    if (ngx_parse_addr_port(cycle->pool, reqmng_conf.addr, (u_char *)addr, ngx_strlen(addr)) != NGX_OK) {

        ngx_log_error(NGX_LOG_ERR, cycle->log, 0,
                      "_reqmng_tcp_on_time:: can't create ngx addr structure from %s", addr);
        return NGX_ERROR;
    }
    reqmng_conf.addr->name.data = (u_char *)addr;
    reqmng_conf.addr->name.len  = ngx_strlen(addr);


    ngx_healthcheck_reqmng_t **reqmng = ngx_array_push(&mc->reqmngs);
    if (!reqmng) {
        ngx_log_error(NGX_LOG_EMERG, cycle->log, 0, "memory allocation error on ngx_http_healthcheck_init_process processing");
    }
    if (ngx_healthcheck_reqmng_init(reqmng, &reqmng_conf) != NGX_OK) {
        return NGX_ERROR;
    }
    return NGX_OK;
}

static ngx_int_t
ngx_http_healthcheck_init_thread(ngx_cycle_t *cycle)
{
    return NGX_OK;
}

static void
ngx_http_healthcheck_exit_thread(ngx_cycle_t *cycle)
{
    return;
}

static void
ngx_http_healthcheck_exit_process(ngx_cycle_t *cycle)
{
    ngx_healthcheck_http_main_t *mc = ngx_http_cycle_get_module_main_conf(cycle, ngx_http_healthcheck_module);
    ngx_ssl_cleanup_ctx(&mc->ssl);

    return;
}

static void
ngx_http_healthcheck_exit_master(ngx_cycle_t *cycle)
{
    return;
}

/* ==================== STREAM MODULE CALLBACKS ==================== */

static ngx_int_t
ngx_stream_healthcheck_init_master(ngx_log_t *log)
{
    return NGX_OK;
}

static ngx_int_t
ngx_stream_healthcheck_init_module(ngx_cycle_t *cycle)
{
    return NGX_OK;
}

static ngx_int_t
ngx_stream_healthcheck_init_process(ngx_cycle_t *cycle)
{
    ngx_healthcheck_http_main_t *mc = ngx_http_cycle_get_module_main_conf(cycle, ngx_http_healthcheck_module);

    if (ngx_ssl_create(&mc->ssl, NGX_SSL_TLSv1_2 | NGX_SSL_TLSv1_3, NULL) != NGX_OK) {
        ngx_log_error(NGX_LOG_EMERG, cycle->log, 0, "ngx_http_healthcheck_init_process:: ngx_ssl_create() failed");
        return NGX_ERROR;
    }
    SSL_CTX_set_verify(mc->ssl.ctx, SSL_VERIFY_NONE, NULL);


    ngx_int_t rr = ngx_array_init(&mc->reqmngs, cycle->pool, 16, sizeof(ngx_healthcheck_reqmng_t *));
    if (rr != NGX_OK) {
        ngx_log_error(NGX_LOG_EMERG, cycle->log, 0, "ngx_array_init failed");
        return NGX_ERROR;
    }

    if ((reqmng_conf.addr = ngx_pcalloc(cycle->pool, sizeof(ngx_addr_t))) == NULL) {
        ngx_log_error(NGX_LOG_ERR, cycle->log, 0,
                      "ngx_http_healthcheck_init_process:: can't allocate addr structure on cycle pool");
        return NGX_ERROR;
    }
    if (ngx_parse_addr_port(cycle->pool, reqmng_conf.addr, (u_char *)addr, ngx_strlen(addr)) != NGX_OK) {

        ngx_log_error(NGX_LOG_ERR, cycle->log, 0,
                      "_reqmng_tcp_on_time:: can't create ngx addr structure from %s", addr);
        return NGX_ERROR;
    }
    reqmng_conf.addr->name.data = (u_char *)addr;
    reqmng_conf.addr->name.len  = ngx_strlen(addr);


    ngx_healthcheck_reqmng_t **reqmng = ngx_array_push(&mc->reqmngs);
    if (!reqmng) {
        ngx_log_error(NGX_LOG_EMERG, cycle->log, 0, "memory allocation error on ngx_http_healthcheck_init_process processing");
    }
    if (ngx_healthcheck_reqmng_init(reqmng, &reqmng_conf) != NGX_OK) {
        return NGX_ERROR;
    }
    return NGX_OK;
}

static ngx_int_t
ngx_stream_healthcheck_init_thread(ngx_cycle_t *cycle)
{
    return NGX_OK;
}

static void
ngx_stream_healthcheck_exit_thread(ngx_cycle_t *cycle)
{
    return;
}

static void
ngx_stream_healthcheck_exit_process(ngx_cycle_t *cycle)
{
    return;
}

static void
ngx_stream_healthcheck_exit_master(ngx_cycle_t *cycle)
{
    return;
}

/* ==================== MODULE DECLARATIONS ==================== */


extern ngx_http_module_t ngx_healthcheck_conf_http;
extern ngx_command_t     ngx_healthcheck_conf_http_directives[];

/* HTTP healthcheck module */
ngx_module_t ngx_http_healthcheck_module = {
    NGX_MODULE_V1,
    &ngx_healthcheck_conf_http,                 /* module context */
    ngx_healthcheck_conf_http_directives,       /* module directives */
    NGX_HTTP_MODULE,                            /* module type */
    ngx_http_healthcheck_init_master,           /* init master */
    ngx_http_healthcheck_init_module,           /* init module */
    ngx_http_healthcheck_init_process,          /* init process */
    ngx_http_healthcheck_init_thread,           /* init thread */
    ngx_http_healthcheck_exit_thread,           /* exit thread */
    ngx_http_healthcheck_exit_process,          /* exit process */
    ngx_http_healthcheck_exit_master,           /* exit master */
    NGX_MODULE_V1_PADDING
};


extern ngx_http_module_t ngx_healthcheck_conf_stream;
extern ngx_command_t     ngx_healthcheck_conf_stream_directives[];

/* Stream healthcheck module */
ngx_module_t ngx_stream_healthcheck_module = {
    NGX_MODULE_V1,
    &ngx_healthcheck_conf_stream ,              /* module context */
    ngx_healthcheck_conf_stream_directives,     /* module directives */
    NGX_STREAM_MODULE,                          /* module type */
    ngx_stream_healthcheck_init_master,         /* init master */
    ngx_stream_healthcheck_init_module,         /* init module */
    ngx_stream_healthcheck_init_process,        /* init process */
    ngx_stream_healthcheck_init_thread,         /* init thread */
    ngx_stream_healthcheck_exit_thread,         /* exit thread */
    ngx_stream_healthcheck_exit_process,        /* exit process */
    ngx_stream_healthcheck_exit_master,         /* exit master */
    NGX_MODULE_V1_PADDING
};
