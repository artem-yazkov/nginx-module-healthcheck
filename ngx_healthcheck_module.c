#include "ngx_healthcheck_conf.h"
#include "ngx_healthcheck_requests.h"



/* ==================== HTTP CONTEXT ==================== */

ngx_module_t ngx_http_healthcheck_module;

static void
ngx_http_shm_on_walk(void *walk_ctx, ngx_hc_peer_cb_pt cb, void *cb_data)
{
    ngx_hc_peer_ref_t            ref = {0};
    ngx_healthcheck_http_main_t *hmc = walk_ctx;
    ngx_rbtree_node_t           *rbnode;
    ngx_array_t                 *hcs;

    rbnode = hmc->upstreams_hcs.root == hmc->upstreams_hcs.sentinel ? NULL :
             ngx_rbtree_min(hmc->upstreams_hcs.root, hmc->upstreams_hcs.sentinel);

    for (; rbnode; rbnode = ngx_rbtree_next(&hmc->upstreams_hcs, rbnode)) {
        ngx_http_upstream_srv_conf_t  *usc = (ngx_http_upstream_srv_conf_t *) rbnode->key;
        ngx_http_upstream_rr_peers_t  *peers;
        ngx_http_upstream_rr_peer_t   *peer;

        ngx_log_debug(NGX_LOG_DEBUG_HTTP, ngx_cycle->log, 0,
                      "hc walk: HTTP upstream \"%V\"", &usc->host);

        peers = usc->peer.data;
        if (peers == NULL) {
            continue;   /* do not abort the whole walk */
        }

        /* prefer configured interval from the first HC of this upstream */
        ref.interval = 5000;
        hcs = ngx_healthcheck_uphc_lookup(&hmc->upstreams_hcs, usc);
        if (hcs && hcs->nelts > 0) {
            ngx_healthcheck_http_hc_t *hc0 =
                ((ngx_healthcheck_http_hc_t **) hcs->elts)[0];
            if (hc0 && hc0->interval) {
                ref.interval = hc0->interval;
            }
        }

#if (NGX_HTTP_UPSTREAM_ZONE)
        if (usc->shm_zone) {
            ngx_http_upstream_rr_peers_rlock(peers);
        }
#endif
        ref.name     = &usc->host;
        ref.upstream = usc;

        for (peer = peers->peer; peer; peer = peer->next) {
            ref.sockaddr = peer->sockaddr;
            ref.socklen  = peer->socklen;
            cb(&ref, cb_data);
        }

        if (peers->next) {
            for (peer = peers->next->peer; peer; peer = peer->next) {
                ref.sockaddr = peer->sockaddr;
                ref.socklen  = peer->socklen;
                cb(&ref, cb_data);
            }
        }
#if (NGX_HTTP_UPSTREAM_ZONE)
        if (usc->shm_zone) {
            ngx_http_upstream_rr_peers_unlock(peers);
        }
#endif
    }
}

static void
ngx_http_reqmng_on_complete(ngx_healthcheck_reqmng_info_t *info)
{
    ngx_log_debug(NGX_LOG_DEBUG_HTTP, ngx_cycle->log, 0,
                  "ngx_http_reqmng_on_complete:: result: %i", info->result);
    ngx_hc_check_finished(info->u_data_ctx, info->u_data_pool, info->u_data,
                          info->result == NGX_OK);
}

static void
ngx_http_shm_on_healthcheck(ngx_hc_shm_ctx_t *ctx, ngx_slab_pool_t *pool,
                            ngx_hc_peer_t *value)
{
    u_char                        buf[NGX_SOCKADDR_STRLEN];
    ngx_uint_t                    len;
    ngx_healthcheck_http_main_t  *hmc;
    ngx_str_t                    *uname;
    ngx_array_t                  *healthchecks;
    ngx_healthcheck_http_hc_t    *hc;
    ngx_healthcheck_reqmng_t     *reqmng;
    ngx_int_t                     rc;

    if (value == NULL) {
        return;
    }

    len = ngx_sock_ntop((struct sockaddr *) &value->sockaddr,
                        value->socklen, buf, sizeof(buf), 1);

    hmc = ngx_http_cycle_get_module_main_conf(ngx_cycle, ngx_http_healthcheck_module);
    if (hmc == NULL) {
        ngx_hc_check_finished(ctx, pool, value, 0);
        return;
    }

    /* SHM peer never stores process-local upstream pointer.
     * Recover the upstream name from the hash node and look up HCs by name. */
    uname = ngx_hc_peer_upstream_name(value);
    if (uname == NULL) {
        ngx_log_error(NGX_LOG_ERR, ngx_cycle->log, 0,
                      "http on_healthcheck: peer has no upstream name");
        ngx_hc_check_finished(ctx, pool, value, 0);
        return;
    }

    healthchecks = ngx_healthcheck_uphc_lookup_by_name(&hmc->upstreams_hcs, uname, 1);
    if (healthchecks == NULL || healthchecks->nelts == 0) {
        ngx_log_error(NGX_LOG_ERR, ngx_cycle->log, 0,
                      "http on_healthcheck: no HC config for upstream \"%V\"", uname);
        ngx_hc_check_finished(ctx, pool, value, 0);
        return;
    }

    hc = ((ngx_healthcheck_http_hc_t **) healthchecks->elts)[0];
    if (hc == NULL) {
        ngx_hc_check_finished(ctx, pool, value, 0);
        return;
    }

    ngx_log_debug(NGX_LOG_DEBUG_HTTP, ngx_cycle->log, 0,
                  "http on_healthcheck: \"%*s\", upstream: \"%V\" (hcs=%ui)",
                  len, buf, uname, healthchecks->nelts);

    {
        ngx_healthcheck_reqmng_request_t request = {
            .module_type = NGX_HTTP_MODULE,
            .cycle       = (ngx_cycle_t *) ngx_cycle,
            .ssl         = &hmc->ssl,
            .hc_http     = hc,
            .hc_stream   = NULL,
            .sockaddr    = (struct sockaddr *) &value->sockaddr,
            .socklen     = value->socklen,
            .on_complete = ngx_http_reqmng_on_complete,
            .u_data_ctx  = ctx,
            .u_data_pool = pool,
            .u_data      = value,
        };

        rc = ngx_healthcheck_reqmng_sent(&reqmng, &request);
        if (rc != NGX_OK) {
            /* probe failed to start -> still must drop the claim ref */
            ngx_hc_check_finished(ctx, pool, value, 0);
        }
    }
}

/* ==================== HTTP MODULE CALLBACKS ==================== */

static ngx_int_t
ngx_http_healthcheck_init_process(ngx_cycle_t *cycle)
{
    ngx_healthcheck_http_main_t *hmc = ngx_http_cycle_get_module_main_conf(cycle, ngx_http_healthcheck_module);
    if (!hmc || !hmc->healthchecks.nelts) {
        return NGX_OK;
    }
    if (ngx_ssl_create(&hmc->ssl, NGX_SSL_TLSv1_2 | NGX_SSL_TLSv1_3, NULL) != NGX_OK) {
        ngx_log_error(NGX_LOG_EMERG, cycle->log, 0, "ngx_http_healthcheck_init_process:: ngx_ssl_create() failed");
        return NGX_ERROR;
    }
    SSL_CTX_set_verify(hmc->ssl.ctx, SSL_VERIFY_NONE, NULL);

    hmc->shm_run = (ngx_hc_run_t) {
        .zone           = hmc->shm,
        .on_walk        = ngx_http_shm_on_walk,
        .walk_ctx       = hmc,
        .on_healthcheck = ngx_http_shm_on_healthcheck
    };
    ngx_hc_start_timers(cycle, &hmc->shm_run);

    return NGX_OK;
}

static void
ngx_http_healthcheck_exit_process(ngx_cycle_t *cycle)
{
    ngx_healthcheck_http_main_t *hmc = ngx_http_cycle_get_module_main_conf(cycle, ngx_http_healthcheck_module);
    if (hmc && hmc->healthchecks.nelts) {
        ngx_ssl_cleanup_ctx(&hmc->ssl);
    }
}

/* ==================== STREAM CONTEXT ==================== */

ngx_module_t ngx_stream_healthcheck_module;

static void
ngx_stream_shm_on_walk(void *walk_ctx, ngx_hc_peer_cb_pt cb, void *cb_data)
{
    ngx_hc_peer_ref_t              ref = {0};
    ngx_healthcheck_stream_main_t *hmc = walk_ctx;
    ngx_rbtree_node_t             *rbnode;
    ngx_array_t                   *hcs;

    rbnode = hmc->upstreams_hcs.root == hmc->upstreams_hcs.sentinel ? NULL :
             ngx_rbtree_min(hmc->upstreams_hcs.root, hmc->upstreams_hcs.sentinel);

    for (; rbnode; rbnode = ngx_rbtree_next(&hmc->upstreams_hcs, rbnode)) {
        ngx_stream_upstream_srv_conf_t  *usc = (ngx_stream_upstream_srv_conf_t *) rbnode->key;
        ngx_stream_upstream_rr_peers_t  *peers;
        ngx_stream_upstream_rr_peer_t   *peer;

        ngx_log_debug(NGX_LOG_DEBUG_STREAM, ngx_cycle->log, 0,
                      "hc walk: STREAM upstream \"%V\"", &usc->host);

        peers = usc->peer.data;
        if (peers == NULL) {
            continue;   /* do not abort the whole walk */
        }

        ref.interval = 5000;
        hcs = ngx_healthcheck_uphc_lookup(&hmc->upstreams_hcs, usc);
        if (hcs && hcs->nelts > 0) {
            ngx_healthcheck_stream_hc_t *hc0 =
                ((ngx_healthcheck_stream_hc_t **) hcs->elts)[0];
            if (hc0 && hc0->interval) {
                ref.interval = hc0->interval;
            }
        }

#if (NGX_STREAM_UPSTREAM_ZONE)
        if (usc->shm_zone) {
            ngx_stream_upstream_rr_peers_rlock(peers);
        }
#endif
        ref.name     = &usc->host;
        ref.upstream = usc;

        for (peer = peers->peer; peer; peer = peer->next) {
            ref.sockaddr = peer->sockaddr;
            ref.socklen  = peer->socklen;
            cb(&ref, cb_data);
        }

        if (peers->next) {
            for (peer = peers->next->peer; peer; peer = peer->next) {
                ref.sockaddr = peer->sockaddr;
                ref.socklen  = peer->socklen;
                cb(&ref, cb_data);
            }
        }
#if (NGX_STREAM_UPSTREAM_ZONE)
        if (usc->shm_zone) {
            ngx_stream_upstream_rr_peers_unlock(peers);
        }
#endif
    }
}

static void
ngx_stream_reqmng_on_complete(ngx_healthcheck_reqmng_info_t *info)
{
    ngx_log_debug(NGX_LOG_DEBUG_STREAM, ngx_cycle->log, 0,
                  "ngx_stream_reqmng_on_complete:: result: %i", info->result);
    ngx_hc_check_finished(info->u_data_ctx, info->u_data_pool, info->u_data,
                          info->result == NGX_OK);
}

static void
ngx_stream_shm_on_healthcheck(ngx_hc_shm_ctx_t *ctx, ngx_slab_pool_t *pool,
                              ngx_hc_peer_t *value)
{
    u_char                          buf[NGX_SOCKADDR_STRLEN];
    ngx_uint_t                      len;
    ngx_healthcheck_stream_main_t  *hmc;
    ngx_str_t                      *uname;
    ngx_array_t                    *healthchecks;
    ngx_healthcheck_stream_hc_t    *hc;
    ngx_healthcheck_reqmng_t       *reqmng;
    ngx_int_t                       rc;

    if (value == NULL) {
        return;
    }

    len = ngx_sock_ntop((struct sockaddr *) &value->sockaddr,
                        value->socklen, buf, sizeof(buf), 1);

    hmc = ngx_stream_cycle_get_module_main_conf(ngx_cycle, ngx_stream_healthcheck_module);
    if (hmc == NULL) {
        ngx_hc_check_finished(ctx, pool, value, 0);
        return;
    }

    uname = ngx_hc_peer_upstream_name(value);
    if (uname == NULL) {
        ngx_log_error(NGX_LOG_ERR, ngx_cycle->log, 0,
                      "stream on_healthcheck: peer has no upstream name");
        ngx_hc_check_finished(ctx, pool, value, 0);
        return;
    }

    healthchecks = ngx_healthcheck_uphc_lookup_by_name(&hmc->upstreams_hcs, uname, 0);
    if (healthchecks == NULL || healthchecks->nelts == 0) {
        ngx_log_error(NGX_LOG_ERR, ngx_cycle->log, 0,
                      "stream on_healthcheck: no HC config for upstream \"%V\"", uname);
        ngx_hc_check_finished(ctx, pool, value, 0);
        return;
    }

    hc = ((ngx_healthcheck_stream_hc_t **) healthchecks->elts)[0];
    if (hc == NULL) {
        ngx_hc_check_finished(ctx, pool, value, 0);
        return;
    }

    ngx_log_debug(NGX_LOG_DEBUG_STREAM, ngx_cycle->log, 0,
                  "stream on_healthcheck: \"%*s\", upstream: \"%V\" (hcs=%ui)",
                  len, buf, uname, healthchecks->nelts);

    {
        ngx_healthcheck_reqmng_request_t request = {
            .module_type = NGX_STREAM_MODULE,
            .cycle       = (ngx_cycle_t *) ngx_cycle,
            .ssl         = &hmc->ssl,
            .hc_http     = NULL,
            .hc_stream   = hc,
            .sockaddr    = (struct sockaddr *) &value->sockaddr,
            .socklen     = value->socklen,
            .on_complete = ngx_stream_reqmng_on_complete,
            .u_data_ctx  = ctx,
            .u_data_pool = pool,
            .u_data      = value,
        };

        rc = ngx_healthcheck_reqmng_sent(&reqmng, &request);
        if (rc != NGX_OK) {
            ngx_hc_check_finished(ctx, pool, value, 0);
        }
    }
}

/* ==================== STREAM MODULE CALLBACKS ==================== */

static ngx_int_t
ngx_stream_healthcheck_init_process(ngx_cycle_t *cycle)
{
    ngx_healthcheck_stream_main_t *hmc = ngx_stream_cycle_get_module_main_conf(cycle, ngx_stream_healthcheck_module);
    if (!hmc || !hmc->healthchecks.nelts) {
        return NGX_OK;
    }
    if (ngx_ssl_create(&hmc->ssl, NGX_SSL_TLSv1_2 | NGX_SSL_TLSv1_3, NULL) != NGX_OK) {
        ngx_log_error(NGX_LOG_EMERG, cycle->log, 0, "ngx_stream_healthcheck_init_process:: ngx_ssl_create() failed");
        return NGX_ERROR;
    }
    SSL_CTX_set_verify(hmc->ssl.ctx, SSL_VERIFY_NONE, NULL);

    hmc->shm_run = (ngx_hc_run_t) {
        .zone           = hmc->shm,
        .on_walk        = ngx_stream_shm_on_walk,
        .walk_ctx       = hmc,
        .on_healthcheck = ngx_stream_shm_on_healthcheck
    };
    ngx_hc_start_timers(cycle, &hmc->shm_run);

    return NGX_OK;
}

static void
ngx_stream_healthcheck_exit_process(ngx_cycle_t *cycle)
{
    ngx_healthcheck_stream_main_t *hmc = ngx_stream_cycle_get_module_main_conf(cycle, ngx_stream_healthcheck_module);
    if (hmc && hmc->healthchecks.nelts) {
        ngx_ssl_cleanup_ctx(&hmc->ssl);
    }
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
    NULL,                                       /* init master */
    NULL,                                       /* init module */
    ngx_http_healthcheck_init_process,          /* init process */
    NULL,                                       /* init thread */
    NULL,                                       /* exit thread */
    ngx_http_healthcheck_exit_process,          /* exit process */
    NULL,                                       /* exit master */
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
    NULL,                                       /* init master */
    NULL,                                       /* init module */
    ngx_stream_healthcheck_init_process,        /* init process */
    NULL,                                       /* init thread */
    NULL,                                       /* exit thread */
    ngx_stream_healthcheck_exit_process,        /* exit process */
    NULL,                                       /* exit master */
    NGX_MODULE_V1_PADDING
};
