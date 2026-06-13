#include <ngx_config.h>
#include <ngx_core.h>
#include <ngx_http.h>
//#include <ngx_http_config.h>
#include <ngx_http_upstream.h>
#include <ngx_stream.h>


//#include <ngx_http_proxy_module.h>
//#include <ngx_http_grpc_module.h>

#include "ngx_healthcheck_conf.h"


/* ==================== HTTP MODULE CONFIGURATION ==================== */

extern ngx_module_t ngx_http_proxy_module;
extern ngx_module_t ngx_http_grpc_module;

static void _hc_http_location_info(ngx_conf_t *cf, ngx_http_core_loc_conf_t *loc)
{
    if (loc->loc_conf) {
        //ngx_log_error(NGX_LOG_WARN, cf->log, 0, "  -> location '%V', ngx_http_proxy_module index : %ui, name: %s",
        //              &loc->name, ngx_http_proxy_module.ctx_index, ngx_http_proxy_module.name);
        ngx_http_upstream_conf_t *puc = loc->loc_conf[ngx_http_proxy_module.ctx_index];
        ngx_http_upstream_conf_t *guc = NULL;

        if (puc && puc->upstream) {
            ngx_log_error(NGX_LOG_WARN, cf->log, 0, "  -> location '%V': proxy backend: %V, proxy ssl: %p",
                          &loc->name, &puc->upstream->host, &puc->ssl_certificate);
        } else if (guc) {
            //ngx_log_error(NGX_LOG_WARN, cf->log, 0, "  -> location '%V': grpc - %V", &loc->name, &puc->upstream->host);
        } else {
            ngx_log_error(NGX_LOG_WARN, cf->log, 0, "  -> location '%V': no pass", &loc->name);
        }
    }

    //ngx_http_proxy_loc_conf_t


    //void *plc =  ngx_http_conf_get_module_loc_conf(cf, ngx_http_proxy_module);
    //ngx_log_error(NGX_LOG_WARN, cf->log, 0, "  -> location '%V': proxy - %p", &loc->name, plc);

}

/*
 *  HTTP context handlers
 */
static ngx_int_t _hc_http_preconfiguration(ngx_conf_t *cf)
{
    return NGX_OK;
}

static ngx_int_t _hc_http_postconfiguration(ngx_conf_t *cf)
{
    ngx_http_upstream_main_conf_t *umc = ngx_http_conf_get_module_main_conf(cf, ngx_http_upstream_module);
    if (umc == NULL) {
        ngx_log_error(NGX_LOG_WARN, cf->log, 0, "failed to get upstream main conf");

        return NGX_ERROR;
    }
    for (ngx_uint_t iup = 0; iup < umc->upstreams.nelts; iup++) {
        ngx_http_upstream_srv_conf_t *usc = ((ngx_http_upstream_srv_conf_t **)umc->upstreams.elts)[iup];
        ngx_log_error(NGX_LOG_WARN, cf->log, 0, "upstream '%V':", &usc->host);

        if (usc->servers == NULL || usc->servers->nelts == 0) {
            ngx_log_error(NGX_LOG_WARN, cf->log, 0, "  -> (no servers)");
            continue;
        }
        for (ngx_uint_t isrv = 0; isrv < usc->servers->nelts; isrv++) {
            ngx_http_upstream_server_t *usrv = &((ngx_http_upstream_server_t *)usc->servers->elts)[isrv];

            for (ngx_uint_t iaddr = 0; iaddr < usrv->naddrs; iaddr++) {
                ngx_log_error(NGX_LOG_WARN, cf->log, 0,"  -> %V%s",
                              &usrv->addrs[iaddr].name, usrv->down ? " [down]" : "");
            }
        }
    }

    ngx_http_core_main_conf_t  *cmc = ngx_http_conf_get_module_main_conf(cf, ngx_http_core_module);
    for (ngx_uint_t isrv = 0; isrv < cmc->servers.nelts; isrv++) {
        ngx_http_core_srv_conf_t *csc = ((ngx_http_core_srv_conf_t **)cmc->servers.elts)[isrv];
        ngx_log_error(NGX_LOG_WARN, cf->log, 0, "server '%V':", &csc->server_name);

        ngx_http_core_loc_conf_t *clc = csc->ctx->loc_conf[ngx_http_core_module.ctx_index];
        if (clc->static_locations) {
            ngx_array_t *stack = ngx_array_create(cf->pool, 32, sizeof(ngx_http_location_tree_node_t *));
            ngx_uint_t   stack_elts = 0;
            if (!stack) {
                ngx_log_error(NGX_LOG_ERR, cf->log, 0, "failed to create stack for location traversal");
                return NGX_ERROR;
            }
            ngx_http_location_tree_node_t **root = ngx_array_push(stack);
            if (!root) {
                ngx_log_error(NGX_LOG_ERR, cf->log, 0, "ngx_array_push allocation failed");
                return NGX_ERROR;
            }
            *root = clc->static_locations;

            while (stack->nelts > stack_elts) {
                ngx_http_location_tree_node_t **nodes = stack->elts;
                ngx_http_location_tree_node_t *node = nodes[stack_elts];
                stack_elts++;

                if (!node) {
                    continue;
                }
                if (node->exact && node->exact->name.len > 0) {
                    _hc_http_location_info(cf, node->exact);
                    nodes = ngx_array_push(stack);
                    if (!nodes) {
                        ngx_log_error(NGX_LOG_ERR, cf->log, 0, "ngx_array_push allocation failed");
                        return NGX_ERROR;
                    }
                    *nodes = node->exact->static_locations;
                }
                if (node->inclusive && node->inclusive->name.len > 0) {
                    _hc_http_location_info(cf, node->inclusive);
                    nodes = ngx_array_push(stack);
                    if (!nodes) {
                        ngx_log_error(NGX_LOG_ERR, cf->log, 0, "ngx_array_push allocation failed");
                        return NGX_ERROR;
                    }
                    *nodes = node->inclusive->static_locations;
                }

                if (node->left) {
                    nodes = ngx_array_push(stack);
                    if (!nodes) {
                        ngx_log_error(NGX_LOG_ERR, cf->log, 0, "ngx_array_push allocation failed");
                        return NGX_ERROR;
                    }
                    *nodes = node->left;
                }
                if (node->tree) {
                    nodes = ngx_array_push(stack);
                    if (!nodes) {
                        ngx_log_error(NGX_LOG_ERR, cf->log, 0, "ngx_array_push allocation failed");
                        return NGX_ERROR;
                    }
                    *nodes = node->tree;
                }
                if (node->right) {
                    nodes = ngx_array_push(stack);
                    if (!nodes) {
                        ngx_log_error(NGX_LOG_ERR, cf->log, 0, "ngx_array_push allocation failed");
                        return NGX_ERROR;
                    }
                    *nodes = node->right;
                }
            }
        }
    }


    return NGX_OK;
}

static void *_hc_http_create_main_conf(ngx_conf_t *cf)
{
    ngx_healthcheck_http_main_t *mcf = ngx_pcalloc(cf->pool, sizeof(ngx_healthcheck_http_main_t));
    if (!mcf) {
        ngx_log_error(NGX_LOG_EMERG, cf->log, 0, "ngx_pcalloc allocation failed");
        return NULL;
    }
    ngx_array_init(&mcf->matches, cf->pool, 4, sizeof(ngx_healthcheck_http_match_t));
    return mcf;
}

static void *_hc_http_create_loc_conf(ngx_conf_t *cf)
{
    ngx_healthcheck_http_loc_t *lcf = ngx_pcalloc(cf->pool, sizeof(ngx_healthcheck_http_loc_t));
    if (!lcf) {
        ngx_log_error(NGX_LOG_EMERG, cf->log, 0, "ngx_pcalloc allocation failed");
        return NULL;
    }
    lcf->health_check = NULL;
    return lcf;
}

static char *_hc_http_merge_loc_conf(ngx_conf_t *cf, void *parent, void *child)
{
    return NGX_CONF_OK;
}

/*
 *  HTTP directive handlers
 */

static char *
_hc_http_directive_health_check(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_conf_log_error(NGX_LOG_WARN, cf, 0, "health_check");

    return NGX_CONF_OK;
}

static char *
_hc_http_directive_match_status(ngx_conf_t *cf, ngx_healthcheck_http_match_t *conf)
{
    for (ngx_uint_t iarg = 0; iarg < cf->args->nelts; iarg++) {
        ngx_str_t *params = cf->args->elts;
        ngx_conf_log_error(NGX_LOG_WARN, cf, 0, "match.status:: [%ui]: \"%V\"", iarg,  &params[iarg]);
    }
    return NGX_CONF_OK;
}

static char *
_hc_http_directive_match_header(ngx_conf_t *cf, ngx_healthcheck_http_match_t *conf)
{
    for (ngx_uint_t iarg = 0; iarg < cf->args->nelts; iarg++) {
        ngx_str_t *params = cf->args->elts;
        ngx_conf_log_error(NGX_LOG_WARN, cf, 0, "match.header:: [%ui]: \"%V\"", iarg,  &params[iarg]);
    }
    return NGX_CONF_OK;
}

static char *
_hc_http_directive_match_body(ngx_conf_t *cf, ngx_healthcheck_http_match_t *conf)
{
    for (ngx_uint_t iarg = 0; iarg < cf->args->nelts; iarg++) {
        ngx_str_t *params = cf->args->elts;
        ngx_conf_log_error(NGX_LOG_WARN, cf, 0, "match.body:: [%ui]: \"%V\"", iarg,  &params[iarg]);
    }
    return NGX_CONF_OK;
}

static char *
_hc_http_directive_match_require(ngx_conf_t *cf, ngx_healthcheck_http_match_t *conf)
{
    for (ngx_uint_t iarg = 0; iarg < cf->args->nelts; iarg++) {
        ngx_str_t *params = cf->args->elts;
        ngx_conf_log_error(NGX_LOG_WARN, cf, 0, "match.require:: [%ui]: \"%V\"", iarg,  &params[iarg]);
    }
    return NGX_CONF_OK;
}

static char *
_hc_http_directives_match(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_healthcheck_http_match_t *match = conf;
    ngx_str_t *name = &((ngx_str_t *)cf->args->elts)[0];

    struct directives_s {
        char *name;
        char *(*handler)(ngx_conf_t *cf, ngx_healthcheck_http_match_t *conf);
    } directives[] = {
        { .name = "status",  .handler = _hc_http_directive_match_status  },
        { .name = "header",  .handler = _hc_http_directive_match_header  },
        { .name = "body",    .handler = _hc_http_directive_match_body    },
        { .name = "require", .handler = _hc_http_directive_match_require },
        { 0 },
    };

    for (ngx_uint_t idir = 0; directives[idir].name; idir++) {
        if ((name->len == ngx_strlen(directives[idir].name)) &&
                !ngx_strcmp(name->data, directives[idir].name)) {
            return directives[idir].handler(cf, match);
        }
    }
    return "unknown directive within \"match\" block";

/*

    for (ngx_uint_t iarg = 0; iarg < cf->args->nelts; iarg++) {
        ngx_str_t *params = cf->args->elts;
        ngx_conf_log_error(NGX_LOG_WARN, cf, 0, "name: \"%V\" match_block:: [%ui]: \"%V\"", &match->name, iarg,  &params[iarg]);
    }

    return NGX_CONF_OK;
*/
}

static char *
_hc_http_directive_match(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_healthcheck_http_main_t  *mcf = conf;
    ngx_healthcheck_http_match_t *match = ngx_array_push(&mcf->matches);
    ngx_conf_t сf_save = *cf;
    char *rv;

    if (!match) {
        return "memory allocation error at \"match\" directive handler";
    }
    ngx_memzero(match, sizeof(ngx_healthcheck_http_match_t));
    match->name = ((ngx_str_t *)cf->args->elts)[1];

    cf->handler = _hc_http_directives_match;
    cf->handler_conf = match;
    rv = ngx_conf_parse(cf, NULL);
    *cf = сf_save;

    return rv;
}

/*
static char *
_hc_http_directive_status(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    return NGX_CONF_OK;

    ngx_conf_log_error(NGX_LOG_WARN, cf, 0, "match.tag:: %ui", ((ngx_healthcheck_http_match_t *) cf->ctx)->tag);
    ngx_conf_log_error(NGX_LOG_WARN, cf, 0, "match.name:: \"%V\"", &((ngx_healthcheck_http_match_t *) cf->ctx)->name);

    return NGX_CONF_OK;
    for (ngx_uint_t iarg = 0; iarg < cf->args->nelts; iarg++) {
        ngx_str_t *params = cf->args->elts;
        ngx_conf_log_error(NGX_LOG_WARN, cf, 0, "match.status:: [%ui]: \"%V\"", iarg,  &params[iarg]);
    }
    return NGX_CONF_OK;
}

static char *
_hc_http_directive_header(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    return NGX_CONF_OK;
}

static char *
_hc_http_directive_body(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    return NGX_CONF_OK;
}

static char *
_hc_http_directive_require(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    return NGX_CONF_OK;
}
*/

ngx_command_t ngx_healthcheck_conf_http_directives[] = {
    { ngx_string("health_check"),
      NGX_HTTP_LOC_CONF | NGX_CONF_1MORE,
      _hc_http_directive_health_check,
      0,
      0,
      NULL },
    { ngx_string("match"),
      NGX_HTTP_MAIN_CONF | NGX_CONF_BLOCK | NGX_CONF_TAKE1,
      _hc_http_directive_match,
      NGX_HTTP_MAIN_CONF_OFFSET,
      0,
      NULL },
/*
    { ngx_string("statuses"),
      NGX_HTTP_MAIN_CONF | NGX_CONF_1MORE,
      _hc_http_directive_status,
      0,
      0,
      NULL },
    { ngx_string("header"),
      NGX_HTTP_MAIN_CONF | NGX_CONF_TAKE123,
      _hc_http_directive_header,
      0,
      0,
      NULL },
    { ngx_string("body"),
      NGX_HTTP_MAIN_CONF | NGX_CONF_TAKE12,
      _hc_http_directive_body,
      0,
      0,
      NULL },
    { ngx_string("require"),
      NGX_HTTP_MAIN_CONF | NGX_CONF_TAKE1,
      _hc_http_directive_require,
      0,
      0,
      NULL },
*/
    ngx_null_command
};

ngx_http_module_t ngx_healthcheck_conf_http = {
    _hc_http_preconfiguration,      /* preconfiguration */
    _hc_http_postconfiguration,     /* postconfiguration */
    _hc_http_create_main_conf,      /* create main configuration */
    NULL,                           /* init main configuration */
    NULL,                           /* create server configuration */
    NULL,                           /* merge server configuration */
    _hc_http_create_loc_conf,       /* create location configuration */
    _hc_http_merge_loc_conf         /* merge location configuration */
};



/* ==================== STREAM MODULE CONFIGURATION ==================== */


typedef struct {
    char dummy;
} ngx_stream_healthcheck_conf_t;

static char *
_hc_stream_directive(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_log_error(NGX_LOG_WARN, cf->log, 0,
                  "STREAM: health_check directive detected in server block");

    return NGX_CONF_OK;
}



/*
 * Stream context handlers
 */
static ngx_int_t _hc_stream_preconfiguration(ngx_conf_t *cf)
{
    return NGX_OK;
}

static ngx_int_t _hc_stream_postconfiguration(ngx_conf_t *cf)
{
    return NGX_OK;
}

static void *_hc_stream_create_main_conf(ngx_conf_t *cf)
{
    ngx_stream_healthcheck_conf_t *conf;

    conf = ngx_pcalloc(cf->pool, sizeof(ngx_stream_healthcheck_conf_t));
    if (conf == NULL) {
        return NULL;
    }

    return conf;
}

static void *_hc_stream_create_srv_conf(ngx_conf_t *cf)
{
    ngx_stream_healthcheck_conf_t *conf;

    conf = ngx_pcalloc(cf->pool, sizeof(ngx_stream_healthcheck_conf_t));
    if (conf == NULL) {
        return NULL;
    }

    return conf;
}

static char *_hc_stream_init_main_conf(ngx_conf_t *cf, void *conf)
{
    return NGX_CONF_OK;
}

static char *_hc_stream_merge_srv_conf(ngx_conf_t *cf, void *parent, void *child)
{
    return NGX_CONF_OK;
}

/*
 * STREAM context
 */

ngx_command_t ngx_healthcheck_conf_stream_directives[] = {
    { ngx_string("health_check"),
      NGX_STREAM_SRV_CONF | NGX_CONF_NOARGS,
      _hc_stream_directive,
      NGX_STREAM_SRV_CONF_OFFSET,
      0,
      NULL },
    ngx_null_command
};

ngx_stream_module_t ngx_healthcheck_conf_stream = {
    _hc_stream_preconfiguration,    /* preconfiguration */
    _hc_stream_postconfiguration,   /* postconfiguration */
    _hc_stream_create_main_conf,    /* create main configuration */
    _hc_stream_init_main_conf,      /* init main configuration */
    _hc_stream_create_srv_conf,     /* create server configuration */
    _hc_stream_merge_srv_conf       /* merge server configuration */
};




