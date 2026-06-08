#include <ngx_config.h>
#include <ngx_core.h>
#include <ngx_http.h>
#include <ngx_stream.h>

/*
 * Health Check Module: HTTP + Stream (Minimal version)
 * Compatible with nginx 1.27+
 */

/* ==================== FORWARD DECLARATIONS ==================== */

extern ngx_module_t ngx_http_healthcheck_module;
extern ngx_module_t ngx_stream_healthcheck_module;

/* ==================== HTTP HEALTHCHECK MODULE ==================== */

/* Empty HTTP configuration structure */
typedef struct {
    char dummy;
} ngx_http_healthcheck_conf_t;

/* HTTP command (directive) handler */
static char *ngx_http_healthcheck_directive(ngx_conf_t *cf, ngx_command_t *cmd, void *conf);

/* HTTP commands (directives) */
static ngx_command_t ngx_http_healthcheck_commands[] = {
    { ngx_string("health_check"),
      NGX_HTTP_LOC_CONF | NGX_CONF_NOARGS,
      ngx_http_healthcheck_directive,
      NGX_HTTP_LOC_CONF_OFFSET,
      0,
      NULL },
    ngx_null_command
};

/* Empty HTTP context functions */
static ngx_int_t ngx_http_healthcheck_preconfiguration(ngx_conf_t *cf)
{
    return NGX_OK;
}

static ngx_int_t ngx_http_healthcheck_postconfiguration(ngx_conf_t *cf)
{
    return NGX_OK;
}

static void *ngx_http_healthcheck_create_main_conf(ngx_conf_t *cf)
{
    ngx_http_healthcheck_conf_t *conf;

    conf = ngx_pcalloc(cf->pool, sizeof(ngx_http_healthcheck_conf_t));
    if (conf == NULL) {
        return NULL;
    }

    return conf;
}

static void *ngx_http_healthcheck_create_srv_conf(ngx_conf_t *cf)
{
    ngx_http_healthcheck_conf_t *conf;

    conf = ngx_pcalloc(cf->pool, sizeof(ngx_http_healthcheck_conf_t));
    if (conf == NULL) {
        return NULL;
    }

    return conf;
}

static void *ngx_http_healthcheck_create_loc_conf(ngx_conf_t *cf)
{
    ngx_http_healthcheck_conf_t *conf;

    conf = ngx_pcalloc(cf->pool, sizeof(ngx_http_healthcheck_conf_t));
    if (conf == NULL) {
        return NULL;
    }

    return conf;
}

static char *ngx_http_healthcheck_init_main_conf(ngx_conf_t *cf, void *conf)
{
    return NGX_CONF_OK;
}

static char *ngx_http_healthcheck_merge_srv_conf(ngx_conf_t *cf, void *parent, void *child)
{
    return NGX_CONF_OK;
}

static char *ngx_http_healthcheck_merge_loc_conf(ngx_conf_t *cf, void *parent, void *child)
{
    return NGX_CONF_OK;
}

/* HTTP module context */
static ngx_http_module_t ngx_http_healthcheck_module_ctx = {
    ngx_http_healthcheck_preconfiguration,      /* preconfiguration */
    ngx_http_healthcheck_postconfiguration,     /* postconfiguration */
    ngx_http_healthcheck_create_main_conf,      /* create main configuration */
    ngx_http_healthcheck_init_main_conf,        /* init main configuration */
    ngx_http_healthcheck_create_srv_conf,       /* create server configuration */
    ngx_http_healthcheck_merge_srv_conf,        /* merge server configuration */
    ngx_http_healthcheck_create_loc_conf,       /* create location configuration */
    ngx_http_healthcheck_merge_loc_conf         /* merge location configuration */
};

/* ==================== STREAM HEALTHCHECK MODULE ==================== */

/* Empty Stream configuration structure */
typedef struct {
    char dummy;
} ngx_stream_healthcheck_conf_t;

/* Stream command (directive) handler */
static char *ngx_stream_healthcheck_directive(ngx_conf_t *cf, ngx_command_t *cmd, void *conf);

/* Stream commands (directives) */
static ngx_command_t ngx_stream_healthcheck_commands[] = {
    { ngx_string("health_check"),
      NGX_STREAM_SRV_CONF | NGX_CONF_NOARGS,
      ngx_stream_healthcheck_directive,
      NGX_STREAM_SRV_CONF_OFFSET,
      0,
      NULL },
    ngx_null_command
};

/* Empty Stream context functions */
static ngx_int_t ngx_stream_healthcheck_preconfiguration(ngx_conf_t *cf)
{
    return NGX_OK;
}

static ngx_int_t ngx_stream_healthcheck_postconfiguration(ngx_conf_t *cf)
{
    return NGX_OK;
}

static void *ngx_stream_healthcheck_create_main_conf(ngx_conf_t *cf)
{
    ngx_stream_healthcheck_conf_t *conf;

    conf = ngx_pcalloc(cf->pool, sizeof(ngx_stream_healthcheck_conf_t));
    if (conf == NULL) {
        return NULL;
    }

    return conf;
}

static void *ngx_stream_healthcheck_create_srv_conf(ngx_conf_t *cf)
{
    ngx_stream_healthcheck_conf_t *conf;

    conf = ngx_pcalloc(cf->pool, sizeof(ngx_stream_healthcheck_conf_t));
    if (conf == NULL) {
        return NULL;
    }

    return conf;
}

static char *ngx_stream_healthcheck_init_main_conf(ngx_conf_t *cf, void *conf)
{
    return NGX_CONF_OK;
}

static char *ngx_stream_healthcheck_merge_srv_conf(ngx_conf_t *cf, void *parent, void *child)
{
    return NGX_CONF_OK;
}

/* Stream module context */
static ngx_stream_module_t ngx_stream_healthcheck_module_ctx = {
    ngx_stream_healthcheck_preconfiguration,    /* preconfiguration */
    ngx_stream_healthcheck_postconfiguration,   /* postconfiguration */
    ngx_stream_healthcheck_create_main_conf,    /* create main configuration */
    ngx_stream_healthcheck_init_main_conf,      /* init main configuration */
    ngx_stream_healthcheck_create_srv_conf,     /* create server configuration */
    ngx_stream_healthcheck_merge_srv_conf       /* merge server configuration */
};

/* ==================== HTTP DIRECTIVE HANDLER ==================== */

static char *
ngx_http_healthcheck_directive(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_http_core_loc_conf_t *clcf;

    clcf = ngx_http_conf_get_module_loc_conf(cf, ngx_http_core_module);

    if (clcf && clcf->name.len > 0) {
        ngx_log_error(NGX_LOG_WARN, cf->log, 0,
                      "HTTP: health_check directive detected in location: %V", &clcf->name);
    } else {
        ngx_log_error(NGX_LOG_WARN, cf->log, 0,
                      "HTTP: health_check directive detected in anonymous location");
    }

    return NGX_CONF_OK;
}

/* ==================== STREAM DIRECTIVE HANDLER ==================== */

static char *
ngx_stream_healthcheck_directive(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_log_error(NGX_LOG_WARN, cf->log, 0,
                  "STREAM: health_check directive detected in server block");

    return NGX_CONF_OK;
}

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

/* HTTP healthcheck module */
ngx_module_t ngx_http_healthcheck_module = {
    NGX_MODULE_V1,
    &ngx_http_healthcheck_module_ctx,           /* module context */
    ngx_http_healthcheck_commands,              /* module directives */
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

/* Stream healthcheck module */
ngx_module_t ngx_stream_healthcheck_module = {
    NGX_MODULE_V1,
    &ngx_stream_healthcheck_module_ctx,         /* module context */
    ngx_stream_healthcheck_commands,            /* module directives */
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
