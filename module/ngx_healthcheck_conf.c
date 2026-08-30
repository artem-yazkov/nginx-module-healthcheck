#include "ngx_healthcheck_conf.h"
#include "ngx_healthcheck_report.h"

ngx_int_t
ngx_strdup_ntchar(ngx_pool_t *pool, ngx_str_t *dst, char *src)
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

ngx_int_t
ngx_strcmp_ntchar(ngx_str_t *left, char *right)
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

ngx_int_t
ngx_healthcheck_strcmp_str(ngx_str_t *left, ngx_str_t *right)
{
    if (left->len < right->len) {
        return -1;
    } else if (left->len > right->len) {
        return 1;
    } else {
        return ngx_strncmp(left->data, right->data, right->len);
    }
}

ngx_int_t
ngx_healthcheck_strcasecmp_str(ngx_str_t *left, ngx_str_t *right)
{
    if (left->len < right->len) {
        return -1;
    } else if (left->len > right->len) {
        return 1;
    } else {
        return ngx_strncasecmp(left->data, right->data, right->len);
    }
}

void *
ngx_healthcheck_uphc_insert(ngx_pool_t *pool, ngx_rbtree_t *tree, void *upstream, void *hc)
{
    ngx_rbtree_key_t    search_key = (ngx_rbtree_key_t) upstream;
    ngx_rbtree_node_t  *node = tree->root;
    ngx_rbtree_node_t  *sentinel = tree->sentinel;

    while (node != sentinel) {
        if (search_key == node->key) {
            void **hcp = ngx_array_push(&((ngx_healthcheck_upstream_rbnode_t *) node)->hcs);
            if (hcp) {
                *hcp = hc;
            }
            return hcp;
        }
        node = (search_key < node->key) ? node->left : node->right;
    }

    ngx_healthcheck_upstream_rbnode_t *item = ngx_pcalloc(pool, sizeof(ngx_healthcheck_upstream_rbnode_t));
    if (item == NULL) {
        return NULL;
    }

    item->node.key = search_key;
    ngx_rbtree_insert(tree, &item->node);

    ngx_array_init(&item->hcs, pool, 4, sizeof(void *));

    void **hcp = ngx_array_push(&item->hcs);
    if (hcp) {
        *hcp = hc;
    }
    return hcp;
}

ngx_array_t *
ngx_healthcheck_uphc_lookup(ngx_rbtree_t *tree, void *upstream)
{
    ngx_rbtree_node_t                  *node, *sentinel;
    ngx_rbtree_key_t                    key;
    ngx_healthcheck_upstream_rbnode_t  *item;

    if (!tree || !upstream ) {
        return NULL;
    }
    key = (ngx_rbtree_key_t) (uintptr_t) upstream;
    node = tree->root;
    sentinel = tree->sentinel;

    while (node != sentinel) {
        if (key < node->key) {
            node = node->left;
            continue;
        }
        if (key > node->key) {
            node = node->right;
            continue;
        }
        item = (ngx_healthcheck_upstream_rbnode_t *) node;
        return &item->hcs;
    }
    return NULL;
}


ngx_array_t *
ngx_healthcheck_uphc_lookup_by_name(ngx_rbtree_t *tree, ngx_str_t *name,
                                    ngx_uint_t is_http)
{
    ngx_rbtree_node_t                  *node, *sentinel;
    ngx_healthcheck_upstream_rbnode_t  *item;
    ngx_str_t                          *host;

    if (tree == NULL || name == NULL || name->len == 0) {
        return NULL;
    }

    sentinel = tree->sentinel;
    if (tree->root == sentinel) {
        return NULL;
    }

    for (node = ngx_rbtree_min(tree->root, sentinel);
         node;
         node = ngx_rbtree_next(tree, node))
    {
        item = (ngx_healthcheck_upstream_rbnode_t *) node;

        if (is_http) {
            host = &((ngx_http_upstream_srv_conf_t *) item->node.key)->host;
        } else {
            host = &((ngx_stream_upstream_srv_conf_t *) item->node.key)->host;
        }

        if (ngx_healthcheck_strcasecmp_str(host, name) == 0) {
            return &item->hcs;
        }
    }

    return NULL;
}


/* =================================================================== */
/* ==================== HTTP MODULE CONFIGURATION ==================== */
/* =================================================================== */

extern ngx_module_t ngx_http_healthcheck_module;
extern ngx_module_t ngx_http_proxy_module;
extern ngx_module_t ngx_stream_healthcheck_module;
ngx_uint_t          ngx_http_generation;   /* postconfig / reload counter */


void
_hc_http_dbg_main(ngx_log_t *log, ngx_healthcheck_http_main_t *hmc)
{
    const char *cmp_names[6] = { " ", "!", "=", "!=", "~", "!~" };

    for (ngx_uint_t imatch = 0; imatch < hmc->matches.nelts; imatch ++) {
        ngx_healthcheck_http_match_t *match = &(((ngx_healthcheck_http_match_t *)hmc->matches.elts)[imatch]);
        ngx_log_error(NGX_LOG_WARN, log, 0, "-> HTTP match block %ui: \"%V\"", imatch, &match->name);

        for (ngx_uint_t istat = 0; istat < match->stat_codes_min.nelts; istat++) {
            ngx_log_error(NGX_LOG_WARN, log, 0, "    -> status: %s %ui-%ui",
                          ((ngx_int_t *)match->stat_codes_not.elts)[istat] ? "!" : " ",
                          ((ngx_int_t *)match->stat_codes_min.elts)[istat],
                          ((ngx_int_t *)match->stat_codes_max.elts)[istat]);
        }

        for (ngx_uint_t ihead = 0; ihead < match->head_names.nelts; ihead++) {
            ngx_log_error(NGX_LOG_WARN, log, 0, "    -> header: \"%V\" %s \"%V\"",
                          &((ngx_str_t *)match->head_names.elts)[ihead],
                          cmp_names[((ngx_int_t *)match->head_cmp.elts)[ihead]],
                          &((ngx_str_t *)match->head_vals.elts)[ihead]);
        }

        for (ngx_uint_t ibody = 0; ibody < match->body_vals.nelts; ibody++) {
            ngx_log_error(NGX_LOG_WARN, log, 0, "    -> body: %s \"%V\"",
                          cmp_names[((ngx_int_t *)match->body_cmp.elts)[ibody]],
                          &((ngx_str_t *)match->body_vals.elts)[ibody]);
        }
    }

    const char *type_names[]  = { "PROTO_UNSET",
                                  "PROTO_UDP", "PROTO_TCP", "PROTO_TLS",
                                  "PROTO_HTTP", "PROTO_HTTPS", "PROTO_GRPC", "PROTO_GRPCS" };
    const ngx_uint_t type_length = sizeof(type_names) / sizeof(type_names[0]);

    ngx_rbtree_node_t *rbnode = hmc->upstreams_hcs.root == hmc->upstreams_hcs.sentinel ? NULL :
            ngx_rbtree_min(hmc->upstreams_hcs.root, hmc->upstreams_hcs.sentinel);

    for (; rbnode; rbnode = ngx_rbtree_next(&hmc->upstreams_hcs, rbnode)) {
        ngx_log_error(NGX_LOG_WARN, log, 0,
                "-> HTTP upstream name \"%V\"", &((ngx_http_upstream_srv_conf_t *) rbnode->key)->host);
        ngx_healthcheck_upstream_rbnode_t *hcs_node = (ngx_healthcheck_upstream_rbnode_t *)rbnode;

        for (ngx_uint_t ihc = 0; ihc < hcs_node->hcs.nelts; ihc++) {
            ngx_healthcheck_http_hc_t *hc = (((ngx_healthcheck_http_hc_t **)hcs_node->hcs.elts)[ihc]);
            ngx_log_error(NGX_LOG_WARN, log, 0,
                    "    -> HTTP health_check directive:          \n"
                    "        -> type:             %ui (%s)        \n"
                    "        -> interval:         %M              \n"
                    "        -> jitter:           %M              \n"
                    "        -> timeout:          %M              \n"
                    "        -> keepalive_time:   %M              \n"
                    "        -> fails:            %ui             \n"
                    "        -> passes:           %ui             \n"
                    "        -> mandatory:        %ui             \n"
                    "        -> port:             %ui             \n"
                    "        -> uri:            \"%V\"            \n"
                    "        -> match:          \"%V\"            \n"
                    "        -> upstream:       \"%V\"            \n"
                    "        -> location:       \"%V\"            \n",

                    hc->type, hc->type >= type_length ? "UNEXPECTED" : type_names[hc->type],
                    hc->interval,
                    hc->jitter,
                    hc->timeout,
                    hc->keepalive_time,
                    hc->fails,
                    hc->passes,
                    hc->mandatory,
                    hc->port,
                   &hc->uri,
                    hc->match ? &hc->match->name : &((ngx_str_t) ngx_string("no match set")),
                   &hc->upstream->host,
                   &hc->clc->name);
        }
    }

}

static void
_hc_http_add_peer(
        ngx_conf_t *cf, ngx_http_upstream_srv_conf_t *us, ngx_http_upstream_rr_peer_t *peer)
{
    ngx_healthcheck_http_main_t *hmc = ngx_http_conf_get_module_main_conf(cf, ngx_http_healthcheck_module);
    ngx_hc_peer_t               *hc_peer;
    ngx_array_t                 *hcs;

    hcs = ngx_healthcheck_uphc_lookup(&hmc->upstreams_hcs, us);
    if (!hcs) {
        return;
    }
    if (hmc && hmc->shm && hmc->shm->data && hmc->shm->shm.addr) {
        ngx_hc_shm_ctx_t *ctx  = hmc->shm->data;
        ngx_slab_pool_t  *pool = (ngx_slab_pool_t *) hmc->shm->shm.addr;

        ngx_uint_t  ihc;

        for (ihc = 0; ihc < hcs->nelts; ihc++) {
            ngx_healthcheck_http_hc_t *hc =
                ((ngx_healthcheck_http_hc_t **) hcs->elts)[ihc];
            ngx_hc_peer_ref_t ref = {
                .name      = &us->host,
                .sockaddr  = peer->sockaddr,
                .socklen   = peer->socklen,
                .upstream  = us,
                .interval  = 5000,
                .jitter    = 0,
                .fails     = 1,
                .passes    = 1,
                .mandatory = 0,
                .hc_id     = hc ? hc->hc_id : ihc
            };

            if (hc) {
                if (hc->interval) {
                    ref.interval = hc->interval;
                }
                ref.jitter = hc->jitter;
                if (hc->fails) {
                    ref.fails = hc->fails;
                }
                if (hc->passes) {
                    ref.passes = hc->passes;
                }
                ref.mandatory = hc->mandatory;
                ref.hc_id = hc->hc_id;
            }

            /* add_peer takes a strong ref; release after registration. */
            hc_peer = ngx_hc_add_peer(ctx, pool, &ref);
            if (hc_peer) {
                ngx_hc_peer_release(ctx, hc_peer);
            }
        }
    }
}

static ngx_uint_t
_hc_http_is_peer_down(
        ngx_http_upstream_rr_peers_t *peers, ngx_http_upstream_rr_peer_t *peer)
{
    ngx_healthcheck_http_main_t *hmc = ngx_http_cycle_get_module_main_conf(ngx_cycle, ngx_http_healthcheck_module);
    ngx_uint_t                   down = 0;

    if (hmc && hmc->shm && hmc->shm->data && hmc->shm->shm.addr) {
        ngx_hc_shm_ctx_t *ctx  = hmc->shm->data;
        ngx_uint_t        found = 0;

        if (peers->name) {
            down = ngx_hc_peer_any_down(ctx, peers->name,
                                        (struct sockaddr *) peer->sockaddr,
                                        peer->socklen, &found);
        }

        if (found == 0) {
            down = ngx_hc_peer_any_down_by_sockaddr(ctx,
                                        (struct sockaddr *) peer->sockaddr,
                                        peer->socklen, &found);
        }
    }
    return down;
}


/*
 *  HTTP context handlers
 */

/*
 * Resolve a compiled-in (or other loaded) HTTP module by name.
 * Dynamic HC must not take an undefined reference to ngx_http_grpc_module:
 * the main binary may be built --without-http_grpc_module.
 */
static ngx_module_t *
_hc_http_find_module(ngx_cycle_t *cycle, const char *name)
{
    ngx_uint_t  i;
    size_t      nlen;

    if (cycle == NULL || cycle->modules == NULL || name == NULL) {
        return NULL;
    }

    nlen = ngx_strlen(name);

    for (i = 0; cycle->modules[i]; i++) {
        ngx_module_t *m = cycle->modules[i];

        if (m->type != NGX_HTTP_MODULE || m->name == NULL) {
            continue;
        }
        /* ngx_module_t.name is char *, not ngx_str_t * */
        if (ngx_strlen(m->name) == nlen
            && ngx_strncmp(m->name, name, nlen) == 0)
        {
            return m;
        }
    }

    return NULL;
}

static ngx_http_upstream_conf_t *
_hc_http_loc_upstream_conf(ngx_conf_t *cf, ngx_http_core_loc_conf_t *clc)
{
    ngx_http_upstream_conf_t *uc;
    ngx_module_t             *grpc;

    uc = (ngx_http_upstream_conf_t *)
         clc->loc_conf[ngx_http_proxy_module.ctx_index];
    if (uc && uc->upstream && (uc->upstream->flags & NGX_HTTP_UPSTREAM_CREATE)) {
        return uc;
    }

    grpc = _hc_http_find_module(cf->cycle, "ngx_http_grpc_module");
    if (grpc) {
        uc = (ngx_http_upstream_conf_t *) clc->loc_conf[grpc->ctx_index];
        if (uc && uc->upstream
            && (uc->upstream->flags & NGX_HTTP_UPSTREAM_CREATE))
        {
            return uc;
        }
    }

    return NULL;
}

static ngx_int_t
_hc_http_postconfiguration(ngx_conf_t *cf)
{
    ngx_healthcheck_http_main_t   *hmc = ngx_http_conf_get_module_main_conf(cf, ngx_http_healthcheck_module);

    ngx_regex_compile_t rc = (ngx_regex_compile_t) {
        .pool = cf->pool,
        .options = NGX_REGEX_CASELESS,
    };
    rc.pattern = (ngx_str_t) ngx_string("^HTTP/([0-9.]+) ([0-9]{3}) (.*)$");
    if (ngx_regex_compile(&rc) != NGX_OK) {
        ngx_log_error(NGX_LOG_ERR, cf->log, 0,
                      "postconfiguration:: can't compile regex pattern: \"%V\"", &rc.err);
        return NGX_ERROR;
    }
    hmc->regex_h1_status = rc.regex;

    rc.pattern = (ngx_str_t) ngx_string("^([^:]+):[ ]*(.*)$");
    if (ngx_regex_compile(&rc) != NGX_OK) {
        ngx_log_error(NGX_LOG_ERR, cf->log, 0,
                      "postconfiguration:: can't compile regex pattern: \"%V\"", &rc.err);
        return NGX_ERROR;
    }
    hmc->regex_h1_header = rc.regex;

    for (ngx_uint_t ihc = 0; ihc < hmc->healthchecks.nelts; ihc ++) {
        ngx_healthcheck_http_hc_t *hc = &(((ngx_healthcheck_http_hc_t *)hmc->healthchecks.elts)[ihc]);
        ngx_http_upstream_conf_t  *uc = _hc_http_loc_upstream_conf(cf, hc->clc);

        if (!uc || !uc->upstream) {
            ngx_log_error(NGX_LOG_EMERG, cf->log, 0,
                    "\"health_check\" directive require local \"proxy_pass\" or "
                    "\"grpc_pass\" with valid \"upstream\" block"
                    " in %V:%ui", hc->cf_file, hc->cf_line);
            return NGX_ERROR;
        }
        hc->upstream = uc->upstream;

        if (hc->match_name.len) {
            for (ngx_uint_t imatch = 0; imatch < hmc->matches.nelts; imatch ++) {
                ngx_healthcheck_http_match_t *match = &(((ngx_healthcheck_http_match_t *)hmc->matches.elts)[imatch]);
                if (ngx_healthcheck_strcasecmp_str(&match->name, &hc->match_name) == 0) {
                    hc->match = match;
                    break;
                }
            }
            if (!hc->match) {
                ngx_log_error(NGX_LOG_EMERG, cf->log, 0,
                        "\"health_check\" require match block \"%V\""
                        " in %V:%ui", &hc->match_name, hc->cf_file, hc->cf_line);
                return NGX_ERROR;
            }
        }

        {
            ngx_array_t *existing = ngx_healthcheck_uphc_lookup(
                                        &hmc->upstreams_hcs, hc->upstream);
            ngx_uint_t   i;

            if (existing) {
                for (i = 0; i < existing->nelts; i++) {
                    ngx_healthcheck_http_hc_t *prev =
                        ((ngx_healthcheck_http_hc_t **) existing->elts)[i];

                    if (prev
                        && prev->type == hc->type
                        && prev->interval == hc->interval
                        && prev->jitter == hc->jitter
                        && prev->timeout == hc->timeout
                        && prev->keepalive_time == hc->keepalive_time
                        && prev->fails == hc->fails
                        && prev->passes == hc->passes
                        && prev->mandatory == hc->mandatory
                        && prev->port == hc->port
                        && ngx_healthcheck_strcmp_str(&prev->uri, &hc->uri) == 0
                        && ngx_healthcheck_strcmp_str(&prev->match_name,
                                                      &hc->match_name) == 0)
                    {
                        ngx_log_error(NGX_LOG_EMERG, cf->log, 0,
                                      "duplicate \"health_check\" for upstream "
                                      "\"%V\" in %V:%ui",
                                      &hc->upstream->host, hc->cf_file,
                                      hc->cf_line);
                        return NGX_ERROR;
                    }
                }
            }

            if (!ngx_healthcheck_uphc_insert(cf->pool,
                                             &hmc->upstreams_hcs,
                                             hc->upstream, hc))
            {
                ngx_log_error(NGX_LOG_EMERG, cf->log, 0,
                              "postconfiguration:: error with creation an "
                              "internal index");
                return NGX_ERROR;
            }

            existing = ngx_healthcheck_uphc_lookup(&hmc->upstreams_hcs,
                                                   hc->upstream);
            hc->hc_id = existing ? existing->nelts - 1 : 0;
        }
        hc->regex_h1_header = hmc->regex_h1_header;
        hc->regex_h1_status = hmc->regex_h1_status;
    }

    //_hc_http_dbg_main(cf->log, hmc);

    ngx_http_healthcheck_add_peer     = _hc_http_add_peer;
    ngx_http_healthcheck_is_peer_down = _hc_http_is_peer_down;

    {
        ngx_uint_t need_shm = (hmc->healthchecks.nelts > 0);
#if (NGX_HEALTHCHECK_STRESS)
        if (hmc->stress_enabled) {
            need_shm = 1;
        }
#endif
        if (need_shm) {
            ngx_str_t  zname = ngx_string("http_healthcheck_zone");
            size_t     zsize = (hmc->shm_size ? hmc->shm_size : (size_t) 1024 * 1024)
                               + ngx_http_generation * ngx_pagesize;

            ngx_shm_zone_t *shm = ngx_shared_memory_add(cf, &zname, zsize,
                                                         &ngx_http_healthcheck_module);
            if (!shm) {
                ngx_log_error(NGX_LOG_EMERG, cf->log, 0,
                              "postconfiguration:: can't create SHM Zone \"%V\"",
                              &zname);
                return NGX_ERROR;
            }
            shm->init = ngx_hc_init_zone;
            shm->data = NULL;
            hmc->shm  = shm;

            ngx_http_generation++;
        }
    }

    return NGX_OK;
}

static void *
_hc_http_create_main_conf(ngx_conf_t *cf)
{
    ngx_healthcheck_http_main_t *mc = ngx_pcalloc(cf->pool, sizeof(ngx_healthcheck_http_main_t));
    if (!mc) {
        ngx_log_error(NGX_LOG_EMERG, cf->log, 0, "ngx_pcalloc allocation failed");
        return NULL;
    }
    ngx_int_t rh = ngx_array_init(&mc->healthchecks, cf->pool, 4, sizeof(ngx_healthcheck_http_hc_t));
    ngx_int_t rm = ngx_array_init(&mc->matches,      cf->pool, 4, sizeof(ngx_healthcheck_http_match_t));
    ngx_rbtree_init(&mc->upstreams_hcs, &mc->upstreams_hcs_se, ngx_rbtree_insert_value);

    if ((rh != NGX_OK) || (rm != NGX_OK)) {
        ngx_log_error(NGX_LOG_EMERG, cf->log, 0, "ngx_array_init failed");
        return NULL;
    }

#if (NGX_HEALTHCHECK_STRESS)
    mc->stress.peers    = 1000;
    mc->stress.delay    = 50;
    mc->stress.overlap  = 20;
    mc->stress.interval = 1000;
    mc->stress.next_idx = 1;          /* 1 -> 127.0.0.1 */
    mc->stress.prev_count = 0;
    mc->stress.prev_idxs  = NULL;
    ngx_str_set(&mc->stress.upstream_name, "hc_stress");
    mc->stress_enabled = 0;
#endif

    return mc;
}

static void *
_hc_http_create_loc_conf(ngx_conf_t *cf)
{
    ngx_healthcheck_http_loc_t *lc;

    lc = ngx_pcalloc(cf->pool, sizeof(ngx_healthcheck_http_loc_t));
    if (lc == NULL) {
        return NULL;
    }

    lc->fl_report = NGX_CONF_UNSET;
    lc->report_fmt = NGX_CONF_UNSET_UINT;

    return lc;
}

static char *
_hc_http_merge_loc_conf(ngx_conf_t *cf, void *parent, void *child)
{
    ngx_healthcheck_http_loc_t *prev = parent;
    ngx_healthcheck_http_loc_t *conf = child;

    ngx_conf_merge_value(conf->fl_report, prev->fl_report, 0);
    ngx_conf_merge_uint_value(conf->report_fmt, prev->report_fmt,
                              NGX_HC_REPORT_TEXT);

    return NGX_CONF_OK;
}

/*
 *  HTTP directive handlers
 */

static char *
_hc_parse_report_fmt(ngx_conf_t *cf, ngx_uint_t *fmt)
{
    ngx_str_t *params = cf->args->elts;

    *fmt = NGX_HC_REPORT_TEXT;

    if (cf->args->nelts == 1) {
        return NGX_CONF_OK;
    }

    if (cf->args->nelts != 2) {
        return "invalid number of arguments in \"health_check_report\"";
    }

    if (!ngx_strcmp_ntchar(&params[1], "text")) {
        *fmt = NGX_HC_REPORT_TEXT;
    } else if (!ngx_strcmp_ntchar(&params[1], "prometheus")) {
        *fmt = NGX_HC_REPORT_PROM;
    } else {
        return "\"health_check_report\" argument must be text or prometheus";
    }

    return NGX_CONF_OK;
}

static char *
_hc_http_directive_health_check_report(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_healthcheck_http_loc_t *lc = conf;
    ngx_http_core_loc_conf_t  *clc = ngx_http_conf_get_module_loc_conf(cf, ngx_http_core_module);
    char                      *rv;

    rv = _hc_parse_report_fmt(cf, &lc->report_fmt);
    if (rv != NGX_CONF_OK) {
        return rv;
    }

    lc->fl_report = 1;
    clc->handler  = ngx_http_shm_report;

    return NGX_CONF_OK;
}

static char *
_hc_http_directive_health_check_shm(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_healthcheck_http_main_t *mc  = conf;

    ngx_str_t *params = cf->args->elts;
    ngx_uint_t nelts  = cf->args->nelts;

    for (ngx_uint_t iarg = 1; iarg < nelts; iarg++) {
        ngx_str_t key = ngx_null_string;
        ngx_str_t val = ngx_null_string;

        char   *eqptr = NULL;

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

        if (!ngx_strcmp_ntchar(&key, "size")) {
            if (!val.len || (mc->shm_size = (size_t)ngx_parse_size(&val)) == (size_t)NGX_ERROR) {
                return "incorrect value for \"size\" argument";
            }
        } else {
            return "invalid parameter for \"health_check_shm\"";
        }
    }

    return NGX_CONF_OK;
}


#if (NGX_HEALTHCHECK_STRESS)

static char *
_hc_http_directive_health_check_stress(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_healthcheck_http_main_t *mc = conf;
    ngx_str_t *params = cf->args->elts;
    ngx_uint_t nelts  = cf->args->nelts;

    mc->stress_enabled = 1;

    for (ngx_uint_t iarg = 1; iarg < nelts; iarg++) {
        ngx_str_t key = ngx_null_string;
        ngx_str_t val = ngx_null_string;
        char     *eqptr;

        if ((eqptr = strchr((char *) params[iarg].data, '='))) {
            key = (ngx_str_t) {
                .len  = (size_t) (eqptr - (char *) params[iarg].data),
                .data = params[iarg].data
            };
            val = (ngx_str_t) {
                .len  = params[iarg].len - key.len - 1,
                .data = (u_char *) eqptr + 1
            };
        } else {
            key = params[iarg];
        }

        if (!ngx_strcmp_ntchar(&key, "peers")) {
            ngx_int_t n = ngx_atoi(val.data, val.len);
            if (n <= 0) {
                return "incorrect value for \"peers\" argument";
            }
            if (n > 65536) {
                return "\"peers\" is too large (max 65536)";
            }
            mc->stress.peers = (ngx_uint_t) n;

        } else if (!ngx_strcmp_ntchar(&key, "delay")) {
            ngx_msec_t d = ngx_parse_time(&val, 0);
            if (d == (ngx_msec_t) NGX_ERROR) {
                return "incorrect value for \"delay\" argument";
            }
            mc->stress.delay = d;

        } else if (!ngx_strcmp_ntchar(&key, "overlap")) {
            ngx_int_t n = ngx_atoi(val.data, val.len);
            if (n < 0 || n > 100) {
                return "\"overlap\" must be in range 0..100";
            }
            mc->stress.overlap = (ngx_uint_t) n;

        } else if (!ngx_strcmp_ntchar(&key, "interval")) {
            ngx_msec_t d = ngx_parse_time(&val, 0);
            if (d == (ngx_msec_t) NGX_ERROR || d == 0) {
                return "incorrect value for \"interval\" argument";
            }
            mc->stress.interval = d;

        } else {
            return "unknown argument in \"health_check_stress\"";
        }
    }

    return NGX_CONF_OK;
}

#endif /* NGX_HEALTHCHECK_STRESS */

static char *
_hc_http_directive_health_check(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_healthcheck_http_main_t  *mc  = conf;
    ngx_http_core_loc_conf_t     *clc = ngx_http_conf_get_module_loc_conf(cf, ngx_http_core_module);

    ngx_healthcheck_http_hc_t *hc = ngx_array_push(&mc->healthchecks);
    if (!hc) {
        return "memory allocation error at \"health_check\" directive handler";
    }
    *hc = (ngx_healthcheck_http_hc_t) {
        .type       = NGX_HEALTHCHECK_PROTO_UNSET,
        .interval   = 5000,
        .jitter     = 0,
        .timeout         = 5000,
        .keepalive_time  = 0,
        .fails           = 1,
        .passes          = 1,
        .uri             = ngx_string("/"),
        .mandatory       = 0,
        .port            = NGX_CONF_UNSET_UINT,

        .cf_file    = &cf->conf_file->file.name,
        .cf_line    =  cf->conf_file->line,

        .match_name = ngx_null_string,
        .match      = NULL,
        .clc        = clc,
        .upstream   = NULL
    };

    ngx_str_t *params = cf->args->elts;
    ngx_uint_t nelts  = cf->args->nelts;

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

        if (!ngx_strcmp_ntchar(&key, "interval")) {
            if (!val.len
                || (hc->interval = ngx_parse_time(&val, 0)) == (ngx_msec_t) NGX_ERROR
                || hc->interval == 0)
            {
                return "incorrect value for \"interval\" argument";
            }
        } else if (!ngx_strcmp_ntchar(&key, "jitter")) {
            if (!val.len || (hc->jitter = ngx_parse_time(&val, 0)) == (ngx_msec_t) NGX_ERROR) {
                return "incorrect value for \"jitter\" argument";
            }
        } else if (!ngx_strcmp_ntchar(&key, "timeout")) {
            if (!val.len
                || (hc->timeout = ngx_parse_time(&val, 0)) == (ngx_msec_t) NGX_ERROR
                || hc->timeout == 0)
            {
                return "incorrect value for \"timeout\" argument";
            }
        } else if (!ngx_strcmp_ntchar(&key, "keepalive_time")) {
            if (!val.len
                || (hc->keepalive_time = ngx_parse_time(&val, 0)) == (ngx_msec_t) NGX_ERROR
                || hc->keepalive_time == 0)
            {
                return "incorrect value for \"keepalive_time\" argument";
            }
        } else if (!ngx_strcmp_ntchar(&key, "fails")) {
            if (!val.len
                || (hc->fails = ngx_atoi(val.data, val.len)) == (ngx_uint_t) NGX_ERROR
                || hc->fails == 0)
            {
                return "incorrect value for \"fails\" argument (must be >= 1)";
            }
        } else if (!ngx_strcmp_ntchar(&key, "passes")) {
            if (!val.len
                || (hc->passes = ngx_atoi(val.data, val.len)) == (ngx_uint_t) NGX_ERROR
                || hc->passes == 0)
            {
                return "incorrect value for \"passes\" argument (must be >= 1)";
            }
        } else if (!ngx_strcmp_ntchar(&key, "uri") && val.len) {
            if (!val.len || ngx_strdup_ntchar(cf->pool, &hc->uri, (char *)val.data) == NGX_ERROR) {
                return "incorrect value/processing error for \"uri\" directive";
            }
        } else if (!ngx_strcmp_ntchar(&key, "mandatory")) {
            if (val.len) {
                return "no value expected for \"mandatory\" directive";
            }
            hc->mandatory = 1;
        } else if (!ngx_strcmp_ntchar(&key, "match")) {
            if (!val.len || ngx_strdup_ntchar(cf->pool, &hc->match_name, (char *)val.data) == NGX_ERROR) {
                return "incorrect value/processing error for \"match\" directive";
            }
        } else if (!ngx_strcmp_ntchar(&key, "port")) {
            if (!val.len
                || (hc->port = ngx_atoi(val.data, val.len)) == (ngx_uint_t) NGX_ERROR
                || hc->port == 0
                || hc->port > 65535)
            {
                return "\"port\" must be in range 1..65535";
            }
        } else if (!ngx_strcmp_ntchar(&key, "type")) {
            if (val.len && !ngx_strcmp_ntchar(&val, "http")) {
                hc->type = NGX_HEALTHCHECK_PROTO_HTTP;
            } else if (val.len && !ngx_strcmp_ntchar(&val, "https")) {
                hc->type = NGX_HEALTHCHECK_PROTO_HTTPS;
            } else if (val.len && !ngx_strcmp_ntchar(&val, "grpc")) {
                hc->type = NGX_HEALTHCHECK_PROTO_GRPC;
            } else if (val.len && !ngx_strcmp_ntchar(&val, "grpcs")) {
                hc->type = NGX_HEALTHCHECK_PROTO_GRPCS;
            } else {
                return "incorrect value for \"type\" argument: should be http/https/grpc/grpcs on HTTP context";
            }
        } else {
            static char errbuf[64];
            ngx_snprintf((u_char *)errbuf, sizeof(errbuf), "unexpected argument: %s", (char *)params[iarg].data);
            return errbuf;
        }
    }

    if (hc->type == NGX_HEALTHCHECK_PROTO_UNSET) {
        return "\"type\" argument is mandatory and should be http/https/grpc/grpcs on HTTP context";
    }

    if (hc->keepalive_time
        && hc->type != NGX_HEALTHCHECK_PROTO_HTTP
        && hc->type != NGX_HEALTHCHECK_PROTO_HTTPS)
    {
        return "\"keepalive_time\" is supported only for type=http or type=https";
    }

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
        size_t len = strspn((char *) params[iarg].data, "0123456789-");
        /* must be pure digits/dashes, non-empty, and fit "999-999" */
        if (len == 0 || len != params[iarg].len || len > 7) {
            return "unexpected arguments for \"status\" directive";
        }
        int scanned = sscanf((char *) params[iarg].data, "%u-%u", &vlmin, &vlmax);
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

    ngx_str_t    *hname = ngx_array_push(&conf->head_names);
    ngx_str_t    *hval  = ngx_array_push(&conf->head_vals);
    ngx_regex_t **hvre  = ngx_array_push(&conf->head_vals_re);
    ngx_int_t    *hcmp  = ngx_array_push(&conf->head_cmp);
    ngx_int_t     rname = NGX_OK;
    ngx_int_t     rval  = NGX_OK;

    if (!hname || !hval || !hcmp) {
        return "memory allocation error while \"header\" directive processing";
    }
    if ((nelts == 2) && ngx_strcmp_ntchar(&params[1], "!")) {
        rname = ngx_strdup_ntchar(cf->pool, hname, (char *)params[1].data);
        rval  = ngx_strdup_ntchar(cf->pool, hval, "");
        *hcmp = NGX_HEALTHCHECK_CMP_PE;
        *hvre = NULL;
        return (rname == NGX_OK && rval == NGX_OK) ? NGX_CONF_OK : errmem;
    }
    if ((nelts == 3) && !ngx_strcmp_ntchar(&params[1], "!")) {
        rname = ngx_strdup_ntchar(cf->pool, hname, (char *)params[2].data);
        rval  = ngx_strdup_ntchar(cf->pool, hval, "");
        *hcmp = NGX_HEALTHCHECK_CMP_NP;
        *hvre = NULL;
        return (rname == NGX_OK && rval == NGX_OK) ? NGX_CONF_OK : errmem;
    }
    if ((nelts == 4) && !ngx_strcmp_ntchar(&params[2], "=")) {
        rname = ngx_strdup_ntchar(cf->pool, hname, (char *)params[1].data);
        rval  = ngx_strdup_ntchar(cf->pool, hval,  (char *)params[3].data);
        *hcmp = NGX_HEALTHCHECK_CMP_EQ;
        *hvre = NULL;
        return (rname == NGX_OK && rval == NGX_OK) ? NGX_CONF_OK : errmem;
    }
    if ((nelts == 4) && !ngx_strcmp_ntchar(&params[2], "!=")) {
        rname = ngx_strdup_ntchar(cf->pool, hname, (char *)params[1].data);
        rval  = ngx_strdup_ntchar(cf->pool, hval,  (char *)params[3].data);
        *hcmp = NGX_HEALTHCHECK_CMP_NE;
        *hvre = NULL;
        return (rname == NGX_OK && rval == NGX_OK) ? NGX_CONF_OK : errmem;
    }
    if ((nelts == 4) && !ngx_strcmp_ntchar(&params[2], "~")) {
        rname = ngx_strdup_ntchar(cf->pool, hname, (char *)params[1].data);
        rval  = ngx_strdup_ntchar(cf->pool, hval,  (char *)params[3].data);
        *hcmp = NGX_HEALTHCHECK_CMP_LK;
        if (rname != NGX_OK || rval != NGX_OK) {
            return errmem;
        }
        {
            ngx_regex_compile_t rc = (ngx_regex_compile_t) {
                .pool = cf->pool,
                .options = NGX_REGEX_CASELESS,
                .pattern = (ngx_str_t) { .len = hval->len, .data = hval->data }
            };
            if (ngx_regex_compile(&rc) != NGX_OK) {
                return "can't interpret \"header\" value as regex pattern";
            }
            *hvre = rc.regex;
        }
        return NGX_CONF_OK;
    }
    if ((nelts == 4) && !ngx_strcmp_ntchar(&params[2], "!~")) {
        rname = ngx_strdup_ntchar(cf->pool, hname, (char *)params[1].data);
        rval  = ngx_strdup_ntchar(cf->pool, hval,  (char *)params[3].data);
        *hcmp = NGX_HEALTHCHECK_CMP_NL;
        if (rname != NGX_OK || rval != NGX_OK) {
            return errmem;
        }
        {
            ngx_regex_compile_t rc = (ngx_regex_compile_t) {
                .pool = cf->pool,
                .options = NGX_REGEX_CASELESS,
                .pattern = (ngx_str_t) { .len = hval->len, .data = hval->data }
            };
            if (ngx_regex_compile(&rc) != NGX_OK) {
                return "can't interpret \"header\" value as regex pattern";
            }
            *hvre = rc.regex;
        }
        return NGX_CONF_OK;
    }

    return "unexpected arguments for \"header\" directive";
}

static char *
_hc_http_directive_match_body(ngx_conf_t *cf, ngx_healthcheck_http_match_t *conf)
{
    char      *errmem = "memory allocation error while \"body\" directive processing";
    ngx_str_t *params = cf->args->elts;
    ngx_uint_t  nelts = cf->args->nelts;

    ngx_str_t    *bval = ngx_array_push(&conf->body_vals);
    ngx_regex_t **bvre = ngx_array_push(&conf->body_vals_re);
    ngx_int_t    *bcmp = ngx_array_push(&conf->body_cmp);
    ngx_int_t     rval = NGX_OK;

    if (!bval || !bcmp) {
        return "memory allocation error while \"body\" directive processing";
    }
    if ((nelts == 3) && !ngx_strcmp_ntchar(&params[1], "=")) {
        rval = ngx_strdup_ntchar(cf->pool, bval, (char *)params[2].data);
        *bcmp = NGX_HEALTHCHECK_CMP_EQ;
        *bvre = NULL;
        return (rval == NGX_OK) ? NGX_CONF_OK : errmem;
    }
    if ((nelts == 3) && !ngx_strcmp_ntchar(&params[1], "!=")) {
        rval = ngx_strdup_ntchar(cf->pool, bval, (char *)params[2].data);
        *bcmp = NGX_HEALTHCHECK_CMP_NE;
        *bvre = NULL;
        return (rval == NGX_OK) ? NGX_CONF_OK : errmem;
    }
    if ((nelts == 3) && !ngx_strcmp_ntchar(&params[1], "~")) {
        rval = ngx_strdup_ntchar(cf->pool, bval, (char *)params[2].data);
        *bcmp = NGX_HEALTHCHECK_CMP_LK;
        if (rval != NGX_OK) {
            return errmem;
        }
        {
            ngx_regex_compile_t rc = (ngx_regex_compile_t) {
                .pool = cf->pool,
                .options = NGX_REGEX_CASELESS,
                .pattern = (ngx_str_t) { .len = bval->len, .data = bval->data }
            };
            if (ngx_regex_compile(&rc) != NGX_OK) {
                return "can't interpret \"body\" value as regex pattern";
            }
            *bvre = rc.regex;
        }
        return NGX_CONF_OK;
    }
    if ((nelts == 3) && !ngx_strcmp_ntchar(&params[1], "!~")) {
        rval = ngx_strdup_ntchar(cf->pool, bval, (char *)params[2].data);
        *bcmp = NGX_HEALTHCHECK_CMP_NL;
        if (rval != NGX_OK) {
            return errmem;
        }
        {
            ngx_regex_compile_t rc = (ngx_regex_compile_t) {
                .pool = cf->pool,
                .options = NGX_REGEX_CASELESS,
                .pattern = (ngx_str_t) { .len = bval->len, .data = bval->data }
            };
            if (ngx_regex_compile(&rc) != NGX_OK) {
                return "can't interpret \"body\" value as regex pattern";
            }
            *bvre = rc.regex;
        }
        return NGX_CONF_OK;
    }

    return "unexpected arguments for \"body\" directive";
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
        if (!ngx_healthcheck_strcasecmp_str(name, &match->name)) {
            return "\"match\" blocks names must be unique";
        }
    }

    ngx_healthcheck_http_match_t *match = ngx_array_push(&mcf->matches);
    ngx_conf_t cf_save = *cf;
    char *rv;

    if (!match) {
        return "memory allocation error at \"match\" directive handler";
    }
    ngx_memzero(match, sizeof(ngx_healthcheck_http_match_t));
    if (ngx_strdup_ntchar(cf->pool, &match->name,
                          (char *) (((ngx_str_t *) cf->args->elts)[1]).data) != NGX_OK)
    {
        return "memory allocation error at \"match\" directive handler";
    }

    ngx_array_init(&match->stat_codes_min, cf->pool, 16, sizeof(ngx_uint_t));
    ngx_array_init(&match->stat_codes_max, cf->pool, 16, sizeof(ngx_uint_t));
    ngx_array_init(&match->stat_codes_not, cf->pool, 16, sizeof(ngx_uint_t));
    ngx_array_init(&match->head_names,     cf->pool, 16, sizeof(ngx_str_t));
    ngx_array_init(&match->head_vals,      cf->pool, 16, sizeof(ngx_str_t));
    ngx_array_init(&match->head_vals_re,   cf->pool, 16, sizeof(ngx_regex_t *));
    ngx_array_init(&match->head_cmp,       cf->pool, 16, sizeof(ngx_uint_t));
    ngx_array_init(&match->body_vals,      cf->pool, 16, sizeof(ngx_str_t));
    ngx_array_init(&match->body_vals_re,   cf->pool, 16, sizeof(ngx_regex_t *));
    ngx_array_init(&match->body_cmp,       cf->pool, 16, sizeof(ngx_uint_t));

    cf->handler = _hc_http_block_match;
    cf->handler_conf = match;
    rv = ngx_conf_parse(cf, NULL);
    *cf = cf_save;

    return rv;
}

ngx_command_t ngx_healthcheck_conf_http_directives[] = {
    { ngx_string("health_check_report"),
      NGX_HTTP_LOC_CONF | NGX_CONF_NOARGS | NGX_CONF_TAKE1,
      _hc_http_directive_health_check_report,
      NGX_HTTP_LOC_CONF_OFFSET,
      0,
      NULL },
    { ngx_string("health_check_shm"),
      NGX_HTTP_MAIN_CONF | NGX_CONF_1MORE,
      _hc_http_directive_health_check_shm,
      NGX_HTTP_MAIN_CONF_OFFSET,
      0,
      NULL },
#if (NGX_HEALTHCHECK_STRESS)
    { ngx_string("health_check_stress"),
      NGX_HTTP_MAIN_CONF | NGX_CONF_1MORE,
      _hc_http_directive_health_check_stress,
      NGX_HTTP_MAIN_CONF_OFFSET,
      0,
      NULL },
#endif
    { ngx_string("health_check"),
      NGX_HTTP_LOC_CONF | NGX_CONF_1MORE,
      _hc_http_directive_health_check,
      NGX_HTTP_MAIN_CONF_OFFSET,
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
    NULL,                           /* preconfiguration              */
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
ngx_uint_t          ngx_stream_generation; /* postconfig / reload counter */

void
_hc_stream_dbg_main(ngx_log_t *log, ngx_healthcheck_stream_main_t *hmc)
{
    const char *cmp_names[6] = { " ", "!", "=", "!=", "~", "!~" };

    for (ngx_uint_t imatch = 0; imatch < hmc->matches.nelts; imatch ++) {
        ngx_healthcheck_stream_match_t *match = &(((ngx_healthcheck_stream_match_t *)hmc->matches.elts)[imatch]);
        ngx_log_error(NGX_LOG_WARN, log, 0, "-> STREAM match block %ui: \"%V\"", imatch, &match->name);
        ngx_log_error(NGX_LOG_WARN, log, 0, "    -> send: \"%V\"", &match->send);

        for (ngx_uint_t iexp = 0; iexp < match->expect.nelts; iexp++) {
            ngx_log_error(NGX_LOG_WARN, log, 0, "    -> expect: %s \"%V\"",
                          cmp_names[((ngx_int_t *)match->expect_cmp.elts)[iexp]],
                          &((ngx_str_t *)match->expect.elts)[iexp]);
        }
    }

    const char *type_names[]  = { "PROTO_UNSET",
                                  "PROTO_UDP", "PROTO_TCP", "PROTO_TLS",
                                  "PROTO_HTTP", "PROTO_HTTPS", "PROTO_GRPC", "PROTO_GRPCS" };
    const ngx_uint_t type_length = sizeof(type_names) / sizeof(type_names[0]);

    ngx_rbtree_node_t *rbnode = hmc->upstreams_hcs.root == hmc->upstreams_hcs.sentinel ? NULL :
            ngx_rbtree_min(hmc->upstreams_hcs.root, hmc->upstreams_hcs.sentinel);

    for (; rbnode; rbnode = ngx_rbtree_next(&hmc->upstreams_hcs, rbnode)) {
        ngx_log_error(NGX_LOG_WARN, log, 0,
                "-> STREAM upstream name \"%V\"", &((ngx_stream_upstream_srv_conf_t *) rbnode->key)->host);
        ngx_healthcheck_upstream_rbnode_t *hcs_node = (ngx_healthcheck_upstream_rbnode_t *)rbnode;

        for (ngx_uint_t ihc = 0; ihc < hcs_node->hcs.nelts; ihc ++) {
            ngx_healthcheck_stream_hc_t *hc = (((ngx_healthcheck_stream_hc_t **)hcs_node->hcs.elts)[ihc]);
            ngx_log_error(NGX_LOG_WARN, log, 0,
                    "    -> STREAM health_check directive:        \n"
                    "        -> type:             %ui (%s)        \n"
                    "        -> interval:         %M              \n"
                    "        -> jitter:           %M              \n"
                    "        -> timeout:          %M              \n"
                    "        -> fails:            %ui             \n"
                    "        -> passes:           %ui             \n"
                    "        -> mandatory:        %ui             \n"
                    "        -> port:             %ui             \n"
                    "        -> match:          \"%V\"            \n"
                    "        -> upstream:       \"%V\"            \n",

                    hc->type, hc->type >= type_length ? "UNEXPECTED" : type_names[hc->type],
                    hc->interval,
                    hc->jitter,
                    hc->timeout,
                    hc->fails,
                    hc->passes,
                    hc->mandatory,
                    hc->port,
                    hc->match ? &hc->match->name : &((ngx_str_t) ngx_string("no match set")),
                   &hc->upstream->host);
        }
    }
}

/*
 *  STREAM context handlers
 */

static void
_hc_stream_add_peer(
        ngx_conf_t *cf, ngx_stream_upstream_srv_conf_t *us, ngx_stream_upstream_rr_peer_t *peer)
{
    ngx_healthcheck_stream_main_t *hmc = ngx_stream_conf_get_module_main_conf(cf, ngx_stream_healthcheck_module);
    ngx_hc_peer_t                 *hc_peer;
    ngx_array_t                   *hcs;

    hcs = ngx_healthcheck_uphc_lookup(&hmc->upstreams_hcs, us);
    if (!hcs) {
        return;
    }
    if (hmc && hmc->shm && hmc->shm->data && hmc->shm->shm.addr) {
        ngx_hc_shm_ctx_t *ctx  = hmc->shm->data;
        ngx_slab_pool_t  *pool = (ngx_slab_pool_t *) hmc->shm->shm.addr;

        ngx_uint_t  ihc;

        for (ihc = 0; ihc < hcs->nelts; ihc++) {
            ngx_healthcheck_stream_hc_t *hc =
                ((ngx_healthcheck_stream_hc_t **) hcs->elts)[ihc];
            ngx_hc_peer_ref_t ref = {
                .name      = &us->host,
                .sockaddr  = peer->sockaddr,
                .socklen   = peer->socklen,
                .upstream  = us,
                .interval  = 5000,
                .jitter    = 0,
                .fails     = 1,
                .passes    = 1,
                .mandatory = 0,
                .hc_id     = hc ? hc->hc_id : ihc
            };

            if (hc) {
                if (hc->interval) {
                    ref.interval = hc->interval;
                }
                ref.jitter = hc->jitter;
                if (hc->fails) {
                    ref.fails = hc->fails;
                }
                if (hc->passes) {
                    ref.passes = hc->passes;
                }
                ref.mandatory = hc->mandatory;
                ref.hc_id = hc->hc_id;
            }

            hc_peer = ngx_hc_add_peer(ctx, pool, &ref);
            if (hc_peer) {
                ngx_hc_peer_release(ctx, hc_peer);
            }
        }
    }
}


static ngx_uint_t
_hc_stream_is_peer_down(
        ngx_stream_upstream_rr_peers_t *peers, ngx_stream_upstream_rr_peer_t *peer)
{
    ngx_healthcheck_stream_main_t *hmc =
            ngx_stream_cycle_get_module_main_conf(ngx_cycle, ngx_stream_healthcheck_module);
    ngx_uint_t                     down = 0;

    if (hmc && hmc->shm && hmc->shm->data && hmc->shm->shm.addr) {
        ngx_hc_shm_ctx_t *ctx  = hmc->shm->data;
        ngx_uint_t        found = 0;

        if (peers->name) {
            down = ngx_hc_peer_any_down(ctx, peers->name,
                                        (struct sockaddr *) peer->sockaddr,
                                        peer->socklen, &found);
        }

        if (found == 0) {
            down = ngx_hc_peer_any_down_by_sockaddr(ctx,
                                        (struct sockaddr *) peer->sockaddr,
                                        peer->socklen, &found);
        }
    }
    return down;
}

static ngx_int_t
_hc_stream_postconfiguration(ngx_conf_t *cf)
{
    ngx_stream_upstream_main_conf_t *umc = ngx_stream_conf_get_module_main_conf(cf, ngx_stream_upstream_module);
    ngx_healthcheck_stream_main_t   *hmc = ngx_stream_conf_get_module_main_conf(cf, ngx_stream_healthcheck_module);

    for (ngx_uint_t ihc = 0; ihc < hmc->healthchecks.nelts; ihc ++) {
        ngx_healthcheck_stream_hc_t *hc = &(((ngx_healthcheck_stream_hc_t *)hmc->healthchecks.elts)[ihc]);

        for (ngx_uint_t iuc = 0; iuc < umc->upstreams.nelts; iuc++) {
            ngx_stream_upstream_srv_conf_t *usc = (((ngx_stream_upstream_srv_conf_t **)umc->upstreams.elts)[iuc]);
            if (ngx_healthcheck_strcasecmp_str(&hc->upstream_name, &usc->host) == 0) {
                if (usc->flags & NGX_STREAM_UPSTREAM_CREATE) {
                    hc->upstream = usc;
                    break;
                }
            }
        }
        if (!hc->upstream) {
            ngx_log_error(NGX_LOG_EMERG, cf->log, 0,
                    "\"health_check\" directive require upstream block \"%V\""
                    " in %V:%ui", &hc->upstream_name, hc->cf_file, hc->cf_line);
            return NGX_ERROR;
        }

        if (hc->match_name.len) {
            for (ngx_uint_t imatch = 0; imatch < hmc->matches.nelts; imatch ++) {
                ngx_healthcheck_stream_match_t *match =
                        &(((ngx_healthcheck_stream_match_t *)hmc->matches.elts)[imatch]);
                if (ngx_healthcheck_strcasecmp_str(&hc->match_name, &match->name) == 0) {
                    hc->match = match;
                    break;
                }
            }
            if (!hc->match) {
                ngx_log_error(NGX_LOG_EMERG, cf->log, 0,
                        "\"health_check\" require match block \"%V\""
                        " in %V:%ui", &hc->match_name, hc->cf_file, hc->cf_line);
                return NGX_ERROR;
            }
        }

        {
            ngx_array_t *existing = ngx_healthcheck_uphc_lookup(
                                        &hmc->upstreams_hcs, hc->upstream);
            ngx_uint_t   i;

            if (existing) {
                for (i = 0; i < existing->nelts; i++) {
                    ngx_healthcheck_stream_hc_t *prev =
                        ((ngx_healthcheck_stream_hc_t **) existing->elts)[i];

                    if (prev
                        && prev->type == hc->type
                        && prev->interval == hc->interval
                        && prev->jitter == hc->jitter
                        && prev->timeout == hc->timeout
                        && prev->fails == hc->fails
                        && prev->passes == hc->passes
                        && prev->mandatory == hc->mandatory
                        && prev->port == hc->port
                        && ngx_healthcheck_strcmp_str(&prev->match_name,
                                                      &hc->match_name) == 0)
                    {
                        ngx_log_error(NGX_LOG_EMERG, cf->log, 0,
                                      "duplicate \"health_check\" for upstream "
                                      "\"%V\" in %V:%ui",
                                      &hc->upstream->host, hc->cf_file,
                                      hc->cf_line);
                        return NGX_ERROR;
                    }
                }
            }

            if (!ngx_healthcheck_uphc_insert(cf->pool,
                                             &hmc->upstreams_hcs,
                                             hc->upstream, hc))
            {
                ngx_log_error(NGX_LOG_EMERG, cf->log, 0,
                              "postconfiguration:: error with creation an "
                              "internal index");
                return NGX_ERROR;
            }

            existing = ngx_healthcheck_uphc_lookup(&hmc->upstreams_hcs,
                                                   hc->upstream);
            hc->hc_id = existing ? existing->nelts - 1 : 0;
        }
    }

    //_hc_stream_dbg_main(cf->log, hmc);
    ngx_stream_healthcheck_add_peer     = _hc_stream_add_peer;
    ngx_stream_healthcheck_is_peer_down = _hc_stream_is_peer_down;

    {
        ngx_uint_t need_shm = (hmc->healthchecks.nelts > 0);
#if (NGX_HEALTHCHECK_STRESS)
        if (hmc->stress_enabled) {
            need_shm = 1;
        }
#endif
        if (need_shm) {
            ngx_str_t  zname = ngx_string("stream_healthcheck_zone");
            size_t     zsize = (hmc->shm_size ? hmc->shm_size : (size_t) 1024 * 1024)
                               + ngx_stream_generation * ngx_pagesize;

            ngx_shm_zone_t *shm = ngx_shared_memory_add(cf, &zname, zsize,
                                                         &ngx_stream_healthcheck_module);
            if (!shm) {
                ngx_log_error(NGX_LOG_EMERG, cf->log, 0,
                              "postconfiguration:: can't create SHM Zone \"%V\"",
                              &zname);
                return NGX_ERROR;
            }
            shm->init = ngx_hc_init_zone;
            shm->data = NULL;
            hmc->shm  = shm;

            ngx_stream_generation++;
        }
    }

    return NGX_OK;
}

static void *
_hc_stream_create_main_conf(ngx_conf_t *cf)
{
    ngx_healthcheck_stream_main_t *mc = ngx_pcalloc(cf->pool, sizeof(ngx_healthcheck_stream_main_t));
    if (!mc) {
        ngx_log_error(NGX_LOG_EMERG, cf->log, 0, "ngx_pcalloc allocation failed");
        return NULL;
    }
    ngx_array_init (&mc->healthchecks, cf->pool, 4, sizeof(ngx_healthcheck_stream_hc_t));
    ngx_array_init (&mc->matches,      cf->pool, 4, sizeof(ngx_healthcheck_stream_match_t));
    ngx_rbtree_init(&mc->upstreams_hcs, &mc->upstreams_hcs_se, ngx_rbtree_insert_value);

#if (NGX_HEALTHCHECK_STRESS)
    mc->stress.peers    = 1000;
    mc->stress.delay    = 50;
    mc->stress.overlap  = 20;
    mc->stress.interval = 1000;
    mc->stress.next_idx = 1;          /* 1 -> 127.0.0.1 */
    mc->stress.prev_count = 0;
    mc->stress.prev_idxs  = NULL;
    ngx_str_set(&mc->stress.upstream_name, "hc_stress");
    mc->stress_enabled = 0;
#endif

    return mc;
}

static void *
_hc_stream_create_srv_conf(ngx_conf_t *cf)
{
    ngx_healthcheck_stream_srv_t *sc = ngx_pcalloc(cf->pool, sizeof(ngx_healthcheck_stream_srv_t));
    if (!sc) {
        ngx_log_error(NGX_LOG_EMERG, cf->log, 0, "ngx_pcalloc allocation failed");
        return NULL;
    }
    sc->fl_report = NGX_CONF_UNSET;
    sc->report_fmt = NGX_CONF_UNSET_UINT;
    return sc;
}

static char *
_hc_stream_merge_srv_conf(ngx_conf_t *cf, void *parent, void *child)
{
    ngx_healthcheck_stream_srv_t  *pc = parent;
    ngx_healthcheck_stream_srv_t  *cc = child;

    ngx_conf_merge_value(cc->fl_report, pc->fl_report, 0);
    ngx_conf_merge_uint_value(cc->report_fmt, pc->report_fmt,
                              NGX_HC_REPORT_TEXT);
    return NGX_CONF_OK;
}

static char *
_hc_stream_directive_health_check_report(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_healthcheck_stream_srv_t *sc = conf;
    ngx_stream_core_srv_conf_t  *csc = ngx_stream_conf_get_module_srv_conf(cf, ngx_stream_core_module);
    char                        *rv;

    rv = _hc_parse_report_fmt(cf, &sc->report_fmt);
    if (rv != NGX_CONF_OK) {
        return rv;
    }

    sc->fl_report = 1;
    csc->handler = ngx_stream_shm_report;

    return NGX_CONF_OK;
}

#if (NGX_HEALTHCHECK_STRESS)

static char *
_hc_stream_directive_health_check_stress(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_healthcheck_stream_main_t *mc = conf;
    ngx_str_t *params = cf->args->elts;
    ngx_uint_t nelts  = cf->args->nelts;

    mc->stress_enabled = 1;

    for (ngx_uint_t iarg = 1; iarg < nelts; iarg++) {
        ngx_str_t key = ngx_null_string;
        ngx_str_t val = ngx_null_string;
        char     *eqptr;

        if ((eqptr = strchr((char *) params[iarg].data, '='))) {
            key = (ngx_str_t) {
                .len  = (size_t) (eqptr - (char *) params[iarg].data),
                .data = params[iarg].data
            };
            val = (ngx_str_t) {
                .len  = params[iarg].len - key.len - 1,
                .data = (u_char *) eqptr + 1
            };
        } else {
            key = params[iarg];
        }

        if (!ngx_strcmp_ntchar(&key, "peers")) {
            ngx_int_t n = ngx_atoi(val.data, val.len);
            if (n <= 0) {
                return "incorrect value for \"peers\" argument";
            }
            if (n > 65536) {
                return "\"peers\" is too large (max 65536)";
            }
            mc->stress.peers = (ngx_uint_t) n;

        } else if (!ngx_strcmp_ntchar(&key, "delay")) {
            ngx_msec_t d = ngx_parse_time(&val, 0);
            if (d == (ngx_msec_t) NGX_ERROR) {
                return "incorrect value for \"delay\" argument";
            }
            mc->stress.delay = d;

        } else if (!ngx_strcmp_ntchar(&key, "overlap")) {
            ngx_int_t n = ngx_atoi(val.data, val.len);
            if (n < 0 || n > 100) {
                return "\"overlap\" must be in range 0..100";
            }
            mc->stress.overlap = (ngx_uint_t) n;

        } else if (!ngx_strcmp_ntchar(&key, "interval")) {
            ngx_msec_t d = ngx_parse_time(&val, 0);
            if (d == (ngx_msec_t) NGX_ERROR || d == 0) {
                return "incorrect value for \"interval\" argument";
            }
            mc->stress.interval = d;

        } else {
            return "unknown argument in \"health_check_stress\"";
        }
    }

    return NGX_CONF_OK;
}

#endif /* NGX_HEALTHCHECK_STRESS */


static char *
_hc_stream_directive_health_check_shm(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_healthcheck_stream_main_t *mc  = conf;

    ngx_str_t *params = cf->args->elts;
    ngx_uint_t nelts  = cf->args->nelts;

    for (ngx_uint_t iarg = 1; iarg < nelts; iarg++) {
        ngx_str_t key = ngx_null_string;
        ngx_str_t val = ngx_null_string;

        char   *eqptr = NULL;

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

        if (!ngx_strcmp_ntchar(&key, "size")) {
            if (!val.len || (mc->shm_size = (size_t)ngx_parse_size(&val)) == (size_t)NGX_ERROR) {
                return "incorrect value for \"size\" argument";
            }
        } else {
            return "invalid parameter for \"health_check_shm\"";
        }
    }

    return NGX_CONF_OK;
}

static char *
_hc_stream_directive_health_check(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_healthcheck_stream_main_t *mc  = conf;
    ngx_stream_core_srv_conf_t    *csc = ngx_stream_conf_get_module_srv_conf(cf, ngx_stream_core_module);

    ngx_healthcheck_stream_hc_t *hc = ngx_array_push(&mc->healthchecks);
    if (!hc) {
        return "memory allocation error at \"health_check\" directive handler";
    }
    *hc = (ngx_healthcheck_stream_hc_t) {
        .type          = NGX_HEALTHCHECK_PROTO_UNSET,
        .interval      = 5000,
        .jitter        = 0,
        .timeout       = 5000,
        .fails         = 1,
        .passes        = 1,
        .mandatory     = 0,
        .port          = NGX_CONF_UNSET_UINT,

        .match_name    = ngx_null_string,
        .upstream_name = ngx_null_string,

        .cf_file       = &cf->conf_file->file.name,
        .cf_line       =  cf->conf_file->line,

        .match         = NULL,
        .upstream      = NULL,
        .csc           = csc
    };

    ngx_str_t *params = cf->args->elts;
    ngx_uint_t nelts  = cf->args->nelts;

    for (ngx_uint_t iarg = 1; iarg < nelts; iarg++) {
        ngx_str_t key = ngx_null_string;
        ngx_str_t val = ngx_null_string;
        char    *eqptr = NULL;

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

        if (!ngx_strcmp_ntchar(&key, "type")) {
            if (val.len && !ngx_strcmp_ntchar(&val, "udp")) {
                hc->type = NGX_HEALTHCHECK_PROTO_UDP;
            } else if (val.len && !ngx_strcmp_ntchar(&val, "tcp")) {
                hc->type = NGX_HEALTHCHECK_PROTO_TCP;
            } else if (val.len && !ngx_strcmp_ntchar(&val, "tls")) {
                hc->type = NGX_HEALTHCHECK_PROTO_TLS;
            } else {
                return "incorrect value for \"type\" argument: should be udp/tcp/tls on STREAM context";
            }
        } else if (!ngx_strcmp_ntchar(&key, "interval")) {
            if (!val.len
                || (hc->interval = ngx_parse_time(&val, 0)) == (ngx_msec_t) NGX_ERROR
                || hc->interval == 0)
            {
                return "incorrect value for \"interval\" argument";
            }
        } else if (!ngx_strcmp_ntchar(&key, "jitter")) {
            if (!val.len || (hc->jitter = ngx_parse_time(&val, 0)) == (ngx_msec_t) NGX_ERROR) {
                return "incorrect value for \"jitter\" argument";
            }
        } else if (!ngx_strcmp_ntchar(&key, "timeout")) {
            if (!val.len
                || (hc->timeout = ngx_parse_time(&val, 0)) == (ngx_msec_t) NGX_ERROR
                || hc->timeout == 0)
            {
                return "incorrect value for \"timeout\" argument";
            }
        } else if (!ngx_strcmp_ntchar(&key, "keepalive_time")) {
            return "\"keepalive_time\" is not supported in stream health_check";
        } else if (!ngx_strcmp_ntchar(&key, "fails")) {
            if (!val.len
                || (hc->fails = ngx_atoi(val.data, val.len)) == (ngx_uint_t) NGX_ERROR
                || hc->fails == 0)
            {
                return "incorrect value for \"fails\" argument (must be >= 1)";
            }
        } else if (!ngx_strcmp_ntchar(&key, "passes")) {
            if (!val.len
                || (hc->passes = ngx_atoi(val.data, val.len)) == (ngx_uint_t) NGX_ERROR
                || hc->passes == 0)
            {
                return "incorrect value for \"passes\" argument (must be >= 1)";
            }
        } else if (!ngx_strcmp_ntchar(&key, "mandatory")) {
            if (val.len) {
                return "no value expected for \"mandatory\" directive";
            }
            hc->mandatory = 1;
        } else if (!ngx_strcmp_ntchar(&key, "port")) {
            if (!val.len
                || (hc->port = ngx_atoi(val.data, val.len)) == (ngx_uint_t) NGX_ERROR
                || hc->port == 0
                || hc->port > 65535)
            {
                return "\"port\" must be in range 1..65535";
            }
        } else if (!ngx_strcmp_ntchar(&key, "match")) {
            if (!val.len || ngx_strdup_ntchar(cf->pool, &hc->match_name, (char *)val.data) == NGX_ERROR) {
                return "incorrect value/processing error for \"match\" directive";
            }
        } else if (!ngx_strcmp_ntchar(&key, "upstream")) {
            if (!val.len || ngx_strdup_ntchar(cf->pool, &hc->upstream_name, (char *)val.data) == NGX_ERROR) {
                return "incorrect value/processing error for \"upstream\" directive";
            }
        } else {
            static char errbuf[64];
            ngx_snprintf((u_char *)errbuf, sizeof(errbuf), "unexpected argument: %s", (char *)params[iarg].data);
            return errbuf;
        }
    }

    if (hc->type == NGX_HEALTHCHECK_PROTO_UNSET) {
        return "\"type\" argument is mandatory and should be udp/tcp/tls on STREAM context";
    }
    if (!hc->upstream_name.len) {
        return "\"upstream\" argument is mandatory and should be valid name of upstream block on STREAM context";
    }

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

    if ((nelts == 3) && !ngx_strcmp_ntchar(&params[0], "expect")) {
        ngx_str_t    *val = ngx_array_push(&match->expect);
        ngx_regex_t **vre = ngx_array_push(&match->expect_re);
        ngx_uint_t   *cmp = ngx_array_push(&match->expect_cmp);
        if (!val || !vre || !cmp) {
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

        if ((*cmp == NGX_HEALTHCHECK_CMP_LK) || (*cmp == NGX_HEALTHCHECK_CMP_NL)) {
            ngx_regex_compile_t rc = (ngx_regex_compile_t) {
                .pool = cf->pool,
                .options = NGX_REGEX_CASELESS,
            };
            rc.pattern = (ngx_str_t) { .len = val->len, .data = val->data };
            if (ngx_regex_compile(&rc) != NGX_OK) {
                return "can't interpret \"expect\" as regex pattern";
            }
            *vre = rc.regex;
        } else {
            *vre = NULL;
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
        if (!ngx_healthcheck_strcmp_str(name, &match->name)) {
            return "duplicate \"match_name\" block";
        }
    }

    ngx_healthcheck_stream_match_t *match = ngx_array_push(&mcf->matches);
    ngx_conf_t cf_save = *cf;
    char *rv;

    if (!match) {
        return "memory allocation error at \"match\" directive handler";
    }

    ngx_memzero(match, sizeof(ngx_healthcheck_stream_match_t));
    if (ngx_strdup_ntchar(cf->pool, &match->name,
                          (char *) (((ngx_str_t *) cf->args->elts)[1]).data) != NGX_OK) {
        return "memory allocation error at \"match\" directive handler";
    }

    ngx_array_init(&match->expect,     cf->pool, 16, sizeof(ngx_str_t));
    ngx_array_init(&match->expect_re,  cf->pool, 16, sizeof(ngx_regex_t *));
    ngx_array_init(&match->expect_cmp, cf->pool, 16, sizeof(ngx_uint_t));

    cf->handler = _hc_stream_block_match;
    cf->handler_conf = match;
    rv = ngx_conf_parse(cf, NULL);
    *cf = cf_save;

    return rv;
}

ngx_command_t ngx_healthcheck_conf_stream_directives[] = {
    { ngx_string("health_check_report"),
      NGX_STREAM_SRV_CONF | NGX_CONF_NOARGS | NGX_CONF_TAKE1,
      _hc_stream_directive_health_check_report,
      NGX_STREAM_SRV_CONF_OFFSET,
      0,
      NULL },
    { ngx_string("health_check_shm"),
      NGX_STREAM_MAIN_CONF | NGX_CONF_1MORE,
      _hc_stream_directive_health_check_shm,
      NGX_STREAM_MAIN_CONF_OFFSET,
      0,
      NULL },
#if (NGX_HEALTHCHECK_STRESS)
    { ngx_string("health_check_stress"),
      NGX_STREAM_MAIN_CONF | NGX_CONF_1MORE,
      _hc_stream_directive_health_check_stress,
      NGX_STREAM_MAIN_CONF_OFFSET,
      0,
      NULL },
#endif
    { ngx_string("health_check"),
      NGX_STREAM_SRV_CONF | NGX_CONF_1MORE,
      _hc_stream_directive_health_check,
      NGX_STREAM_MAIN_CONF_OFFSET,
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
    NULL,                           /* preconfiguration            */
    _hc_stream_postconfiguration,   /* postconfiguration           */
    _hc_stream_create_main_conf,    /* create main configuration   */
    NULL,                           /* init main configuration     */
    _hc_stream_create_srv_conf,     /* create server configuration */
    _hc_stream_merge_srv_conf       /* merge server configuration  */
};
