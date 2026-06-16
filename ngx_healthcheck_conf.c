#include "ngx_healthcheck_conf.h"


ngx_int_t ngx_strdup_ntchar(ngx_pool_t *pool, ngx_str_t *dst, char *src)
{
    if (!dst || !src) {
        return NGX_ERROR;
    }
    size_t  lsrc = ngx_strlen(src);
    u_char *cdst = ngx_pnalloc(pool, lsrc);
    if (!cdst) {
        return NGX_ERROR;
    }
    ngx_memcpy(cdst, src, lsrc);
    *dst = (ngx_str_t){ .len = lsrc, .data = cdst };

    return NGX_OK;
}

ngx_int_t ngx_strcmp_ntchar(ngx_str_t *left, char *right)
{
    size_t  lright = ngx_strlen(right);
    if (left->len < lright) {
        return -1;
    } else if (left->len > lright) {
        return 1;
    } else {
        return ngx_strncmp(left->data, right, lright);
    }
}

ngx_int_t ngx_strcmp_str(ngx_str_t *left, ngx_str_t *right)
{
    if (left->len < right->len) {
        return -1;
    } else if (left->len > right->len) {
        return 1;
    } else {
        return ngx_strncmp(left->data, right->data, right->len);
    }
}

/* =================================================================== */
/* ==================== HTTP MODULE CONFIGURATION ==================== */
/* =================================================================== */


extern ngx_module_t ngx_http_healthcheck_module;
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
    ngx_log_error(NGX_LOG_WARN, cf->log, 0, "HTTP:");

    ngx_healthcheck_http_main_t *mc = ngx_http_conf_get_module_main_conf(cf, ngx_http_healthcheck_module);

    for (ngx_uint_t ihc = 0; ihc < mc->healthchecks.nelts; ihc ++) {
        ngx_healthcheck_http_hc_t *hcc = &(((ngx_healthcheck_http_hc_t *)mc->healthchecks.elts)[ihc]);
        ngx_log_error(NGX_LOG_WARN, cf->log, 0, "  -> health check location: \"%V\", match block: \"%V\"",
                      &hcc->loc_core->name, hcc->match ? &hcc->match->name : &(ngx_str_t )ngx_string("(no match)"));

        ngx_conf_log_error(NGX_LOG_WARN, cf, 0, "    -> "
                           "interval: %M, jitter: %M, fails: %ui, passes: %ui, uri: \"%V\", mandatory: %ui, persistent: %ui, match: \"%V\", "
                           "port: %ui, type: \"%V\", keepalive_time: %M",
                           hcc->opts->interval,
                           hcc->opts->jitter,
                           hcc->opts->fails,
                           hcc->opts->passes,
                           &hcc->opts->uri,
                           hcc->opts->mandatory,
                           hcc->opts->persistent,
                           &hcc->opts->match,
                           hcc->opts->port,
                           &hcc->opts->type,
                           hcc->opts->keepalive);
    }

    const char *cmp_names[6] = { " ", "!", "=", "!=", "~", "!~" };

    for (ngx_uint_t imatch = 0; imatch < mc->matches.nelts; imatch ++) {
        ngx_healthcheck_http_match_t *match = &(((ngx_healthcheck_http_match_t *)mc->matches.elts)[imatch]);
        ngx_log_error(NGX_LOG_WARN, cf->log, 0, "  -> match block %ui: \"%V\"", imatch, &match->name);

        for (ngx_uint_t istat = 0; istat < match->stat_codes_min.nelts; istat++) {
            ngx_log_error(NGX_LOG_WARN, cf->log, 0, "    -> status: %s %ui-%ui",
                          ((ngx_int_t *)match->stat_codes_not.elts)[istat] ? "!" : " ",
                          ((ngx_int_t *)match->stat_codes_min.elts)[istat],
                          ((ngx_int_t *)match->stat_codes_max.elts)[istat]);
        }

        for (ngx_uint_t ihead = 0; ihead < match->head_names.nelts; ihead++) {
            ngx_log_error(NGX_LOG_WARN, cf->log, 0, "    -> header: \"%V\" %s \"%V\"",
                          &((ngx_str_t *)match->head_names.elts)[ihead],
                          cmp_names[((ngx_int_t *)match->head_cmp.elts)[ihead]],
                          &((ngx_str_t *)match->head_vals.elts)[ihead]);
        }

        for (ngx_uint_t ibody = 0; ibody < match->body_vals.nelts; ibody++) {
            ngx_log_error(NGX_LOG_WARN, cf->log, 0, "    -> body: %s \"%V\"",
                          cmp_names[((ngx_int_t *)match->body_cmp.elts)[ibody]],
                          &((ngx_str_t *)match->body_vals.elts)[ibody]);
        }
    }

    return NGX_OK;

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
    ngx_healthcheck_http_main_t *mc = ngx_pcalloc(cf->pool, sizeof(ngx_healthcheck_http_main_t));
    if (!mc) {
        ngx_log_error(NGX_LOG_EMERG, cf->log, 0, "ngx_pcalloc allocation failed");
        return NULL;
    }
    ngx_int_t rh = ngx_array_init(&mc->healthchecks, cf->pool, 4, sizeof(ngx_healthcheck_http_hc_t));
    ngx_int_t rm = ngx_array_init(&mc->matches,      cf->pool, 4, sizeof(ngx_healthcheck_http_match_t));

    if ((rh != NGX_OK) || (rm != NGX_OK)) {
        ngx_log_error(NGX_LOG_EMERG, cf->log, 0, "ngx_array_init failed");
        return NULL;
    }
    return mc;
}

static void *_hc_http_create_loc_conf(ngx_conf_t *cf)
{
    ngx_healthcheck_http_loc_t *lc = ngx_pcalloc(cf->pool, sizeof(ngx_healthcheck_http_loc_t));
    if (!lc) {
        ngx_log_error(NGX_LOG_EMERG, cf->log, 0, "ngx_pcalloc allocation failed");
        return NULL;
    }
    *lc = (ngx_healthcheck_http_loc_t) {
        .is_present = 0,
        .interval   = 5000,
        .jitter     = 0,
        .fails      = 1,
        .passes     = 1,
        .uri        = ngx_string("/"),
        .mandatory  = 0,
        .persistent = 0,
        .match      = ngx_null_string,
        .port       = NGX_CONF_UNSET_UINT,
        .type       = ngx_null_string,
        .keepalive  = 0
    };
    return lc;
}

static char *_hc_http_merge_loc_conf(ngx_conf_t *cf, void *parent, void *child)
{
    ngx_healthcheck_http_main_t  *mc = ngx_http_conf_get_module_main_conf(cf, ngx_http_healthcheck_module);
    ngx_http_core_loc_conf_t    *clc = ngx_http_conf_get_module_loc_conf(cf, ngx_http_core_module);
    ngx_http_upstream_conf_t    *plc = ngx_http_conf_get_module_loc_conf(cf, ngx_http_proxy_module);
    ngx_healthcheck_http_loc_t   *lc = child;

    if (lc->is_present) {
        ngx_healthcheck_http_hc_t *hcc = ngx_array_push(&mc->healthchecks);
        if (!hcc) {
            return "memory allocation error on merge_loc_conf processing";
        }
        if (!plc || !plc->upstream || !plc->upstream->servers) {
            return "require \"proxy_pass\" configured with some upstream block";
        }
        *hcc = (ngx_healthcheck_http_hc_t) { .loc_core = clc, .upstream = plc, .opts = lc };
        if (lc->match.len) {
            ngx_uint_t imatch = 0;
            for (; imatch < mc->matches.nelts; imatch ++) {
                ngx_healthcheck_http_match_t *match = &(((ngx_healthcheck_http_match_t *)mc->matches.elts)[imatch]);
                if (!ngx_strcmp_str(&match->name, &lc->match)) {
                    hcc->match    = match;
                    break;
                }
            }
            if (imatch == mc->matches.nelts) {
                return "\"match\" argument present, but according match block not found";
            }
        }
    }
    return NGX_CONF_OK;
}

/*
 *  HTTP directive handlers
 */

static char *
_hc_http_directive_health_check(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_healthcheck_http_loc_t *lc = conf;

    ngx_str_t *params = cf->args->elts;
    ngx_uint_t nelts = cf->args->nelts;

    for (ngx_uint_t iarg = 1; iarg < nelts; iarg++) {
        ngx_str_t key = ngx_null_string;
        ngx_str_t val = ngx_null_string;
        char     *eqptr = NULL;

        if ((eqptr = strchr((char *)params[iarg].data, '='))) {
            key = (ngx_str_t) {
                .len = eqptr - (char *)params[iarg].data,
                .data = params[iarg].data
            };
            val = (ngx_str_t) {
                .len = params[iarg].len - key.len - 1,
                .data = (u_char *) eqptr + 1
            };
        } else {
            key = params[iarg];
        }

        if (!ngx_strcmp_ntchar(&key, "interval") && val.len) {
            if ((lc->interval = ngx_parse_time(&val, 0)) == (ngx_msec_t) NGX_ERROR) {
                return "unexpected value for \"interval\" argument";
            }
        } else if (!ngx_strcmp_ntchar(&key, "jitter") && val.len) {
            if ((lc->jitter = ngx_parse_time(&val, 0)) == (ngx_msec_t) NGX_ERROR) {
                return "unexpected value for \"jitter\" argument";
            }
        } else if (!ngx_strcmp_ntchar(&key, "fails") && val.len) {
            if ((lc->fails = ngx_atoi(val.data, val.len)) == (ngx_msec_t) NGX_ERROR) {
                return "unexpected value for \"fails\" argument";
            }
        } else if (!ngx_strcmp_ntchar(&key, "passes") && val.len) {
            if ((lc->passes = ngx_atoi(val.data, val.len)) == (ngx_msec_t) NGX_ERROR) {
                return "unexpected value for \"passes\" argument";
            }
        } else if (!ngx_strcmp_ntchar(&key, "uri") && val.len) {
            if (ngx_strdup_ntchar(cf->pool, &lc->uri, (char *)val.data) == NGX_ERROR) {
                return "memory allocation error while \"uri\" directive processing";
            }
        } else if (!ngx_strcmp_ntchar(&key, "mandatory") && !val.len) {
            lc->mandatory = 1;

        } else if (!ngx_strcmp_ntchar(&key, "persistent") && !val.len) {
            lc->persistent = 1;

        } else if (!ngx_strcmp_ntchar(&key, "match") && val.len) {
            if (ngx_strdup_ntchar(cf->pool, &lc->match, (char *)val.data) == NGX_ERROR) {
                return "memory allocation error while \"match\" directive processing";
            }
        } else if (!ngx_strcmp_ntchar(&key, "port") && val.len) {
            if ((lc->port = ngx_atoi(val.data, val.len)) == (ngx_msec_t) NGX_ERROR) {
                return "unexpected value for \"port\" argument";
            }
        } else if (!ngx_strcmp_ntchar(&key, "type") && val.len) {
            if (ngx_strdup_ntchar(cf->pool, &lc->type, (char *)val.data) == NGX_ERROR) {
                return "memory allocation error while \"type\" directive processing";
            }
        } else if (!ngx_strcmp_ntchar(&key, "keepalive_time") && val.len) {
            if ((lc->keepalive = ngx_parse_time(&val, 0)) == (ngx_msec_t) NGX_ERROR) {
                return "unexpected value for \"keepalive_time\" argument";
            }
        } else {
            static char errbuf[64];
            ngx_snprintf((u_char *)errbuf, sizeof(errbuf), "unexpected argument: %s", (char *)params[iarg].data);
            return errbuf;
        }
    }
    lc->is_present = 1;
    return NGX_CONF_OK;
}

static char *
_hc_http_directive_match_status(ngx_conf_t *cf, ngx_healthcheck_http_match_t *conf)
{
    ngx_str_t *params = cf->args->elts;
    ngx_uint_t nelts = cf->args->nelts;

    if ((nelts <= 1) || ((nelts == 2) && !ngx_strcmp_ntchar(&params[1], "!"))) {
        return "unexpected arguments for \"status\" directive";
    }
    ngx_uint_t flnot = ngx_strcmp_ntchar(&params[1], "!") ? 0 : 1;
    ngx_uint_t iarg = flnot ? 2 : 1;
    uint32_t   vlmin = 0, vlmax = 0;
    for (; iarg < cf->args->nelts; iarg++) {
        size_t len = strspn((char *)params[iarg].data, "0123456789-");
        if (!len && (len != params[iarg].len) && (len > (3 + 1 + 3))) {
            return "unexpected arguments for \"status\" directive";
        }
        int scanned = sscanf((char *)params[iarg].data, "%u-%u", &vlmin, &vlmax);
        if (scanned == 1) {
            vlmax = vlmin;
        }
        if ((scanned < 1) || (vlmin > 999) || (vlmax > 999) || (vlmin > vlmax)) {
            return "unexpected arguments for \"status\" directive";
        }

        ngx_uint_t *pvlmin = ngx_array_push(&conf->stat_codes_min);
        ngx_uint_t *pvlmax = ngx_array_push(&conf->stat_codes_max);
        ngx_uint_t *pflnot = ngx_array_push(&conf->stat_codes_not);
        if (!pvlmin || !pvlmax || !pflnot) {
            return "memory allocation error while \"status\" directive processing";
        }
        *pvlmin = vlmin;
        *pvlmax = vlmax;
        *pflnot = flnot;
    }
    return NGX_CONF_OK;
}

static char *
_hc_http_directive_match_header(ngx_conf_t *cf, ngx_healthcheck_http_match_t *conf)
{
    char      *errmem = "memory allocation error while \"match\" directive processing";
    ngx_str_t *params = cf->args->elts;
    ngx_uint_t nelts = cf->args->nelts;

    ngx_str_t *hname = ngx_array_push(&conf->head_names);
    ngx_str_t *hval  = ngx_array_push(&conf->head_vals);
    ngx_int_t *hcmp  = ngx_array_push(&conf->head_cmp);
    ngx_int_t  rname = NGX_OK;
    ngx_int_t  rval  = NGX_OK;

    if (!hname || !hval || !hcmp) {
        return "memory allocation error while \"header\" directive processing";
    }
    if ((nelts == 2) && ngx_strcmp_ntchar(&params[1], "!")) {
        rname = ngx_strdup_ntchar(cf->pool, hname, (char *)params[1].data);
        rval  = ngx_strdup_ntchar(cf->pool, hval, "");
        *hcmp = NGX_HEALTHCHECK_CMP_PE;
        return (rname == NGX_OK && rval == NGX_OK) ? NGX_CONF_OK : errmem;
    }
    if ((nelts == 3) && !ngx_strcmp_ntchar(&params[1], "!")) {
        rname = ngx_strdup_ntchar(cf->pool, hname, (char *)params[2].data);
        rval  = ngx_strdup_ntchar(cf->pool, hval, "");
        *hcmp = NGX_HEALTHCHECK_CMP_NP;
        return (rname == NGX_OK && rval == NGX_OK) ? NGX_CONF_OK : errmem;
    }
    if ((nelts == 4) && !ngx_strcmp_ntchar(&params[2], "=")) {
        rname = ngx_strdup_ntchar(cf->pool, hname, (char *)params[1].data);
        rval  = ngx_strdup_ntchar(cf->pool, hval,  (char *)params[3].data);
        *hcmp = NGX_HEALTHCHECK_CMP_EQ;
        return (rname == NGX_OK && rval == NGX_OK) ? NGX_CONF_OK : errmem;
    }
    if ((nelts == 4) && !ngx_strcmp_ntchar(&params[2], "!=")) {
        rname = ngx_strdup_ntchar(cf->pool, hname, (char *)params[1].data);
        rval  = ngx_strdup_ntchar(cf->pool, hval,  (char *)params[3].data);
        *hcmp = NGX_HEALTHCHECK_CMP_NE;
        return (rname == NGX_OK && rval == NGX_OK) ? NGX_CONF_OK : errmem;
    }
    if ((nelts == 4) && !ngx_strcmp_ntchar(&params[2], "~")) {
        rname = ngx_strdup_ntchar(cf->pool, hname, (char *)params[1].data);
        rval  = ngx_strdup_ntchar(cf->pool, hval,  (char *)params[3].data);
        *hcmp = NGX_HEALTHCHECK_CMP_LK;
        return (rname == NGX_OK && rval == NGX_OK) ? NGX_CONF_OK : errmem;
    }
    if ((nelts == 4) && !ngx_strcmp_ntchar(&params[2], "!~")) {
        rname = ngx_strdup_ntchar(cf->pool, hname, (char *)params[1].data);
        rval  = ngx_strdup_ntchar(cf->pool, hval,  (char *)params[3].data);
        *hcmp = NGX_HEALTHCHECK_CMP_NL;
        return (rname == NGX_OK && rval == NGX_OK) ? NGX_CONF_OK : errmem;
    }
    return "unexpected arguments for \"header\" directive";
}

static char *
_hc_http_directive_match_body(ngx_conf_t *cf, ngx_healthcheck_http_match_t *conf)
{
    char      *errmem = "memory allocation error while \"body\" directive processing";
    ngx_str_t *params = cf->args->elts;
    ngx_uint_t nelts = cf->args->nelts;

    ngx_str_t *bval = ngx_array_push(&conf->body_vals);
    ngx_int_t *bcmp = ngx_array_push(&conf->body_cmp);
    ngx_int_t  rval = NGX_OK;

    if (!bval || !bcmp) {
        return "memory allocation error while \"body\" directive processing";
    }
    if ((nelts == 3) && !ngx_strcmp_ntchar(&params[1], "=")) {
        rval = ngx_strdup_ntchar(cf->pool, bval, (char *)params[2].data);
        *bcmp = NGX_HEALTHCHECK_CMP_EQ;
        return (rval == NGX_OK) ? NGX_CONF_OK : errmem;
    }
    if ((nelts == 3) && !ngx_strcmp_ntchar(&params[1], "!=")) {
        rval = ngx_strdup_ntchar(cf->pool, bval, (char *)params[2].data);
        *bcmp = NGX_HEALTHCHECK_CMP_NE;
        return (rval == NGX_OK) ? NGX_CONF_OK : errmem;
    }
    if ((nelts == 3) && !ngx_strcmp_ntchar(&params[1], "~")) {
        rval = ngx_strdup_ntchar(cf->pool, bval, (char *)params[2].data);
        *bcmp = NGX_HEALTHCHECK_CMP_LK;
        return (rval == NGX_OK) ? NGX_CONF_OK : errmem;
    }
    if ((nelts == 3) && !ngx_strcmp_ntchar(&params[1], "!~")) {
        rval = ngx_strdup_ntchar(cf->pool, bval, (char *)params[2].data);
        *bcmp = NGX_HEALTHCHECK_CMP_NL;
        return (rval == NGX_OK) ? NGX_CONF_OK : errmem;
    }
    return "unexpected arguments for \"body\" directive";
}

static char *
_hc_http_directive_match_require(ngx_conf_t *cf, ngx_healthcheck_http_match_t *conf)
{
    char       *errmem = "memory allocation error while \"require\" directive processing";
    ngx_str_t  *params = cf->args->elts;
    ngx_uint_t  nelts  = cf->args->nelts;

    if (nelts <= 1) {
        return "unexpected arguments for \"require\" directive";
    }
    for (ngx_uint_t iarg = 1; iarg < cf->args->nelts; iarg++) {
        ngx_str_t *vname = ngx_array_push(&conf->variables);
        if (ngx_strdup_ntchar(cf->pool, vname, (char *)params[iarg].data) != NGX_OK) {
            return errmem;
        }
    }
    return NGX_CONF_OK;
}

static char *
_hc_http_block_match(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_healthcheck_http_match_t *match = conf;
    ngx_str_t                    *name = &((ngx_str_t *)cf->args->elts)[0];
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
        if (ngx_strcmp_ntchar(name, directives[idir].name) == 0) {
            return directives[idir].handler(cf, match);
        }
    }
    return "unexpected directive within \"match\" block";
}

static char *
_hc_http_directive_match(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_healthcheck_http_main_t  *mcf  = conf;
    ngx_str_t                    *name = &(((ngx_str_t *)cf->args->elts)[1]);

    for (ngx_uint_t imatch = 0; imatch < mcf->matches.nelts; imatch ++) {
        ngx_healthcheck_http_match_t *match = &(((ngx_healthcheck_http_match_t *)mcf->matches.elts)[imatch]);
        if (!ngx_strcmp_str(name, &match->name)) {
            return "duplicate \"match\" block";
        }
    }

    ngx_healthcheck_http_match_t *match = ngx_array_push(&mcf->matches);
    ngx_conf_t сf_save = *cf;
    char *rv;

    if (!match) {
        return "memory allocation error at \"match\" directive handler";
    }
    ngx_memzero(match, sizeof(ngx_healthcheck_http_match_t));
    ngx_strdup_ntchar(cf->pool, &match->name, (char *)(((ngx_str_t *)cf->args->elts)[1]).data);

    ngx_array_init(&match->stat_codes_min, cf->pool, 32, sizeof(ngx_uint_t));
    ngx_array_init(&match->stat_codes_max, cf->pool, 32, sizeof(ngx_uint_t));
    ngx_array_init(&match->stat_codes_not, cf->pool, 32, sizeof(ngx_uint_t));
    ngx_array_init(&match->head_names,     cf->pool, 32, sizeof(ngx_str_t));
    ngx_array_init(&match->head_vals,      cf->pool, 32, sizeof(ngx_str_t));
    ngx_array_init(&match->head_cmp,       cf->pool, 32, sizeof(ngx_uint_t));
    ngx_array_init(&match->body_vals,      cf->pool, 32, sizeof(ngx_str_t));
    ngx_array_init(&match->body_cmp,       cf->pool, 32, sizeof(ngx_uint_t));
    ngx_array_init(&match->variables,      cf->pool, 32, sizeof(ngx_str_t));

    cf->handler = _hc_http_block_match;
    cf->handler_conf = match;
    rv = ngx_conf_parse(cf, NULL);
    *cf = сf_save;

    return rv;
}

ngx_command_t ngx_healthcheck_conf_http_directives[] = {
    { ngx_string("health_check"),
      NGX_HTTP_LOC_CONF | NGX_CONF_1MORE,
      _hc_http_directive_health_check,
      NGX_HTTP_LOC_CONF_OFFSET,
      0,
      NULL },
    { ngx_string("match"),
      NGX_HTTP_MAIN_CONF | NGX_CONF_BLOCK | NGX_CONF_TAKE1,
      _hc_http_directive_match,
      NGX_HTTP_MAIN_CONF_OFFSET,
      0,
      NULL },
    ngx_null_command
};

ngx_http_module_t ngx_healthcheck_conf_http = {
    _hc_http_preconfiguration,      /* preconfiguration              */
    _hc_http_postconfiguration,     /* postconfiguration             */
    _hc_http_create_main_conf,      /* create main configuration     */
    NULL,                           /* init main configuration       */
    NULL,                           /* create server configuration   */
    NULL,                           /* merge server configuration    */
    _hc_http_create_loc_conf,       /* create location configuration */
    _hc_http_merge_loc_conf         /* merge location configuration  */
};


/* ===================================================================== */
/* ==================== STREAM MODULE CONFIGURATION ==================== */
/* ===================================================================== */

extern ngx_module_t ngx_stream_healthcheck_module;

static ngx_int_t _hc_stream_preconfiguration(ngx_conf_t *cf)
{
    return NGX_OK;
}

static ngx_int_t _hc_stream_postconfiguration(ngx_conf_t *cf)
{
    ngx_log_error(NGX_LOG_WARN, cf->log, 0, "STREAM:");

    ngx_healthcheck_stream_main_t *mc = ngx_stream_conf_get_module_main_conf(cf, ngx_stream_healthcheck_module);

    const char *cmp_names[6] = { " ", "!", "=", "!=", "~", "!~" };

    for (ngx_uint_t ihc = 0; ihc < mc->healthchecks.nelts; ihc ++) {
        ngx_healthcheck_stream_hc_t *hcc = &(((ngx_healthcheck_stream_hc_t *)mc->healthchecks.elts)[ihc]);
        ngx_log_error(NGX_LOG_WARN, cf->log, 0, "  -> health check server; match block: \"%V\"",
                      hcc->match ? &hcc->match->name : &(ngx_str_t )ngx_string("(no match)"));

        ngx_conf_log_error(NGX_LOG_WARN, cf, 0, "    -> "
                           "interval: %M, jitter: %M, fails: %ui, passes: %ui, mandatory: %ui, persistent: %ui, match: \"%V\", "
                           "port: %ui, type: \"%V\"",
                           hcc->opts->interval,
                           hcc->opts->jitter,
                           hcc->opts->fails,
                           hcc->opts->passes,
                           hcc->opts->mandatory,
                           hcc->opts->persistent,
                           &hcc->opts->match,
                           hcc->opts->port,
                           &hcc->opts->type);
    }

    for (ngx_uint_t imatch = 0; imatch < mc->matches.nelts; imatch ++) {
        ngx_healthcheck_stream_match_t *match = &(((ngx_healthcheck_stream_match_t *)mc->matches.elts)[imatch]);
        ngx_log_error(NGX_LOG_WARN, cf->log, 0, "  -> match block %ui: \"%V\"", imatch, &match->name);
        ngx_log_error(NGX_LOG_WARN, cf->log, 0, "    -> send: \"%V\"", &match->send);

        for (ngx_uint_t iexp = 0; iexp < match->expect.nelts; iexp++) {
            ngx_log_error(NGX_LOG_WARN, cf->log, 0, "    -> expect: %s \"%V\"",
                          cmp_names[((ngx_int_t *)match->expect_cmp.elts)[iexp]],
                          &(((ngx_str_t *)match->expect.elts)[iexp]));
        }
    }
    return NGX_OK;
}

static void *_hc_stream_create_main_conf(ngx_conf_t *cf)
{
    ngx_healthcheck_stream_main_t *mc = ngx_pcalloc(cf->pool, sizeof(ngx_healthcheck_stream_main_t));
    if (!mc) {
        ngx_log_error(NGX_LOG_EMERG, cf->log, 0, "ngx_pcalloc allocation failed");
        return NULL;
    }
    ngx_array_init(&mc->healthchecks, cf->pool, 4, sizeof(ngx_healthcheck_stream_hc_t));
    ngx_array_init(&mc->matches,      cf->pool, 4, sizeof(ngx_healthcheck_stream_match_t));

    return mc;
}

static void *_hc_stream_create_srv_conf(ngx_conf_t *cf)
{
    ngx_healthcheck_stream_srv_t *sc = ngx_pcalloc(cf->pool, sizeof(ngx_healthcheck_stream_srv_t));
    if (!sc) {
        ngx_log_error(NGX_LOG_EMERG, cf->log, 0, "ngx_pcalloc allocation failed");
        return NULL;
    }
    *sc = (ngx_healthcheck_stream_srv_t) {
        .is_present = 0,
        .interval   = 5000,
        .jitter     = 0,
        .fails      = 1,
        .passes     = 1,
        .mandatory  = 0,
        .persistent = 0,
        .match      = ngx_null_string,
        .port       = NGX_CONF_UNSET_UINT,
        .type       = ngx_null_string
    };
    return sc;
}

static char *_hc_stream_merge_srv_conf(ngx_conf_t *cf, void *parent, void *child)
{
    ngx_healthcheck_stream_main_t  *mc = ngx_stream_conf_get_module_main_conf(cf, ngx_stream_healthcheck_module);
    ngx_stream_core_srv_conf_t    *csc = ngx_stream_conf_get_module_srv_conf(cf, ngx_stream_core_module);
    ngx_healthcheck_stream_srv_t   *sc = child;

    if (sc->is_present) {
        ngx_healthcheck_stream_hc_t *hcc = ngx_array_push(&mc->healthchecks);
        if (!hcc) {
            return "memory allocation error on merge_loc_conf processing";
        }
        *hcc = (ngx_healthcheck_stream_hc_t) { .srv_core = csc, .opts = sc };
        if (sc->match.len) {
            ngx_uint_t imatch = 0;
            for (; imatch < mc->matches.nelts; imatch ++) {
                ngx_healthcheck_stream_match_t *match = &(((ngx_healthcheck_stream_match_t *)mc->matches.elts)[imatch]);
                if (!ngx_strcmp_str(&match->name, &sc->match)) {
                    hcc->match    = match;
                    break;
                }
            }
            if (imatch == mc->matches.nelts) {
                return "\"match\" argument present, but no according match block found";
            }
        }
    }
    return NGX_CONF_OK;
}

static char *
_hc_stream_directive_health_check(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_healthcheck_stream_srv_t *lc = conf;

    ngx_str_t *params = cf->args->elts;
    ngx_uint_t nelts = cf->args->nelts;

    for (ngx_uint_t iarg = 1; iarg < nelts; iarg++) {
        ngx_str_t key = ngx_null_string;
        ngx_str_t val = ngx_null_string;
        char     *eqptr = NULL;

        if ((eqptr = strchr((char *)params[iarg].data, '='))) {
            key = (ngx_str_t) {
                .len = eqptr - (char *)params[iarg].data,
                .data = params[iarg].data
            };
            val = (ngx_str_t) {
                .len = params[iarg].len - key.len - 1,
                .data = (u_char *) eqptr + 1
            };
        } else {
            key = params[iarg];
        }

        if (!ngx_strcmp_ntchar(&key, "interval") && val.len) {
            if ((lc->interval = ngx_parse_time(&val, 0)) == (ngx_msec_t) NGX_ERROR) {
                return "unexpected value for \"interval\" argument";
            }
        } else if (!ngx_strcmp_ntchar(&key, "jitter") && val.len) {
            if ((lc->jitter = ngx_parse_time(&val, 0)) == (ngx_msec_t) NGX_ERROR) {
                return "unexpected value for \"jitter\" argument";
            }
        } else if (!ngx_strcmp_ntchar(&key, "fails") && val.len) {
            if ((lc->fails = ngx_atoi(val.data, val.len)) == (ngx_msec_t) NGX_ERROR) {
                return "unexpected value for \"fails\" argument";
            }
        } else if (!ngx_strcmp_ntchar(&key, "passes") && val.len) {
            if ((lc->passes = ngx_atoi(val.data, val.len)) == (ngx_msec_t) NGX_ERROR) {
                return "unexpected value for \"passes\" argument";
            }
        } else if (!ngx_strcmp_ntchar(&key, "mandatory") && !val.len) {
            lc->mandatory = 1;

        } else if (!ngx_strcmp_ntchar(&key, "persistent") && !val.len) {
            lc->persistent = 1;

        } else if (!ngx_strcmp_ntchar(&key, "match") && val.len) {
            if (ngx_strdup_ntchar(cf->pool, &lc->match, (char *)val.data) == NGX_ERROR) {
                return "memory allocation error while \"match\" directive processing";
            }
        } else if (!ngx_strcmp_ntchar(&key, "port") && val.len) {
            if ((lc->port = ngx_atoi(val.data, val.len)) == (ngx_msec_t) NGX_ERROR) {
                return "unexpected value for \"port\" argument";
            }
        } else if (!ngx_strcmp_ntchar(&key, "type") && val.len) {
            if (ngx_strdup_ntchar(cf->pool, &lc->type, (char *)val.data) == NGX_ERROR) {
                return "memory allocation error while \"type\" directive processing";
            }
        } else {
            static char errbuf[64];
            ngx_snprintf((u_char *)errbuf, sizeof(errbuf), "unexpected argument: %s", (char *)params[iarg].data);
            return errbuf;
        }
    }
    lc->is_present = 1;
    return NGX_CONF_OK;
}

static char *
_hc_stream_block_match(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    char *errmsg_send   = "memory allocation error at \"send\" directive processing";
    char *errmsg_expect = "memory allocation error at \"expect\" directive processing";

    ngx_healthcheck_stream_match_t *match = conf;
    ngx_str_t                      *params = cf->args->elts;
    ngx_uint_t                      nelts = cf->args->nelts;

    if ((nelts == 2) && !ngx_strcmp_ntchar(&params[0], "send") && !match->send.len) {
        ngx_int_t rval = ngx_strdup_ntchar(cf->pool, &match->send, (char *)params[1].data);
        return (rval == NGX_OK) ? NGX_CONF_OK : errmsg_send;
    }

    if ((nelts == 2) && !ngx_strcmp_ntchar(&params[0], "expect")) {
        ngx_str_t  *val = ngx_array_push(&match->expect);
        ngx_uint_t *cmp = ngx_array_push(&match->expect_cmp);
        if (!val || !cmp) {
            return  errmsg_expect;
        }
        *cmp = NGX_HEALTHCHECK_CMP_PE;
        ngx_int_t rval = ngx_strdup_ntchar(cf->pool, val, (char *)params[1].data);
        return (rval == NGX_OK) ? NGX_CONF_OK : errmsg_expect;
    }

    if ((nelts == 3) && !ngx_strcmp_ntchar(&params[0], "expect")) {
        ngx_str_t  *val = ngx_array_push(&match->expect);
        ngx_uint_t *cmp = ngx_array_push(&match->expect_cmp);
        if (!val || !cmp) {
            return  errmsg_expect;
        }
        ngx_int_t rval = ngx_strdup_ntchar(cf->pool, val, (char *)params[2].data);
        if (rval != NGX_OK) {
            return  errmsg_expect;
        }

        if (!ngx_strcmp_ntchar(&params[1], "=")) {
            *cmp = NGX_HEALTHCHECK_CMP_EQ;
        } else if (!ngx_strcmp_ntchar(&params[1], "!=")) {
            *cmp = NGX_HEALTHCHECK_CMP_NE;
        } else if (!ngx_strcmp_ntchar(&params[1], "~")) {
            *cmp = NGX_HEALTHCHECK_CMP_LK;
        } else if (!ngx_strcmp_ntchar(&params[1], "!~")) {
            *cmp = NGX_HEALTHCHECK_CMP_NL;
        } else {
            return "unexpected arguments at \"expect\" directive processing";
        }
        return NGX_CONF_OK;
    }

    return "unexpected directive";
}

static char *
_hc_stream_directive_match(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_healthcheck_stream_main_t  *mcf  = conf;
    ngx_str_t                      *name = &(((ngx_str_t *)cf->args->elts)[1]);

    for (ngx_uint_t imatch = 0; imatch < mcf->matches.nelts; imatch ++) {
        ngx_healthcheck_stream_match_t *match = &(((ngx_healthcheck_stream_match_t *)mcf->matches.elts)[imatch]);
        if (!ngx_strcmp_str(name, &match->name)) {
            return "duplicate \"match\" block";
        }
    }

    ngx_healthcheck_stream_match_t *match = ngx_array_push(&mcf->matches);
    ngx_conf_t сf_save = *cf;
    char *rv;

    if (!match) {
        return "memory allocation error at \"match\" directive handler";
    }
    ngx_memzero(match, sizeof(ngx_healthcheck_http_match_t));
    ngx_strdup_ntchar(cf->pool, &match->name, (char *)(((ngx_str_t *)cf->args->elts)[1]).data);

    ngx_array_init(&match->expect,     cf->pool, 32, sizeof(ngx_str_t));
    ngx_array_init(&match->expect_cmp, cf->pool, 32, sizeof(ngx_uint_t));

    cf->handler = _hc_stream_block_match;
    cf->handler_conf = match;
    rv = ngx_conf_parse(cf, NULL);
    *cf = сf_save;

    return rv;
}

ngx_command_t ngx_healthcheck_conf_stream_directives[] = {
    { ngx_string("health_check"),
      NGX_STREAM_SRV_CONF | NGX_CONF_1MORE,
      _hc_stream_directive_health_check,
      NGX_STREAM_SRV_CONF_OFFSET,
      0,
      NULL },
    { ngx_string("match"),
      NGX_STREAM_MAIN_CONF | NGX_CONF_BLOCK | NGX_CONF_TAKE1,
      _hc_stream_directive_match,
      NGX_STREAM_MAIN_CONF_OFFSET,
      0,
      NULL },
    ngx_null_command
};

ngx_stream_module_t ngx_healthcheck_conf_stream = {
    _hc_stream_preconfiguration,    /* preconfiguration            */
    _hc_stream_postconfiguration,   /* postconfiguration           */
    _hc_stream_create_main_conf,    /* create main configuration   */
    NULL,                           /* init main configuration     */
    _hc_stream_create_srv_conf,     /* create server configuration */
    _hc_stream_merge_srv_conf       /* merge server configuration  */
};




