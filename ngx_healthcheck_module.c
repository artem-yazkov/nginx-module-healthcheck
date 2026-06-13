#include <ngx_config.h>
#include <ngx_core.h>
#include <ngx_http.h>
#include <ngx_stream.h>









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
