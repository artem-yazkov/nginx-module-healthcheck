#include "ngx_healthcheck_conf.h"
#include "ngx_healthcheck_requests.h"



/* ==================== HTTP CONTEXT ==================== */

ngx_module_t ngx_http_healthcheck_module;

static void
ngx_http_shm_on_walk(void *walk_ctx, ngx_hc_peer_cb_pt cb, void *cb_data)
{
    ngx_hc_peer_ref_t ref = {0};
    ref.interval = 5000;
    ngx_healthcheck_http_main_t *hmc = walk_ctx;

    ngx_rbtree_node_t *rbnode = hmc->upstreams_hcs.root == hmc->upstreams_hcs.sentinel ? NULL :
            ngx_rbtree_min(hmc->upstreams_hcs.root, hmc->upstreams_hcs.sentinel);

    for (; rbnode; rbnode = ngx_rbtree_next(&hmc->upstreams_hcs, rbnode)) {
        ngx_log_error(NGX_LOG_WARN, ngx_cycle->log, 0,
                "-> HTTP upstream name \"%V\"", &((ngx_http_upstream_srv_conf_t *) rbnode->key)->host);

        ngx_http_upstream_srv_conf_t  *usc = (ngx_http_upstream_srv_conf_t *) rbnode->key;
        ngx_http_upstream_rr_peers_t  *peers;
        ngx_http_upstream_rr_peer_t   *peer;

        peers = usc->peer.data;
        if (peers == NULL) {
            return;
        }
#if (NGX_HTTP_UPSTREAM_ZONE)
        if (usc->shm_zone) {
            ngx_http_upstream_rr_peers_rlock(peers);
        }
#endif
        ref.name = &usc->host;
        ref.upstream = usc;

        for (peer = peers->peer; peer; peer = peer->next) {
            ref.sockaddr = peer->sockaddr;
            ref.socklen = peer->socklen;
            cb(&ref, cb_data);
        }

        if (peers->next) {
            for (peer = peers->next->peer; peer; peer = peer->next) {
                ref.sockaddr = peer->sockaddr;
                ref.socklen = peer->socklen;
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
    ngx_log_error(NGX_LOG_WARN, ngx_cycle->log, 0, "ngx_http_reqmng_on_complete");
    ngx_hc_check_finished(info->u_data_ctx, info->u_data_pool, info->u_data, info->result == NGX_OK);
}

static void
ngx_http_shm_on_healthcheck(ngx_hc_shm_ctx_t *ctx, ngx_slab_pool_t *pool, ngx_hc_peer_t *value)
{
    u_char      buf[NGX_SOCKADDR_STRLEN];
    ngx_uint_t  len = ngx_sock_ntop((struct sockaddr *) &value->sockaddr,
                                     value->socklen, buf, sizeof(buf), 1);

    ngx_healthcheck_http_main_t  *hmc = ngx_http_cycle_get_module_main_conf(ngx_cycle, ngx_http_healthcheck_module);
    ngx_http_upstream_srv_conf_t *usc = value->upstream;
    ngx_array_t *healthchecks         = ngx_healthcheck_uphc_lookup(&hmc->upstreams_hcs, usc);

    ngx_log_error(NGX_LOG_EMERG, ngx_cycle->log, 0, "http on_healthcheck: \"%*s\", upstream: \"%V\" (%ui)",
            len, buf, &usc->host, healthchecks->nelts);

    ngx_healthcheck_reqmng_request_t request = {
        .module_type = NGX_HTTP_MODULE,
        .cycle       = (ngx_cycle_t *) ngx_cycle,
        .ssl         = &hmc->ssl,
        .hc_http     = ((ngx_healthcheck_http_hc_t **)healthchecks->elts)[0],
        .hc_stream   = NULL,
        .sockaddr    = (struct sockaddr *) &value->sockaddr,
        .socklen     = value->socklen,
        .on_complete = ngx_http_reqmng_on_complete,
        .u_data_ctx  = ctx,
        .u_data_pool = pool,
        .u_data      = value,
    };

    ngx_healthcheck_reqmng_t *reqmng;
    ngx_healthcheck_reqmng_sent(&reqmng, &request);

    //ngx_hc_check_finished(ctx, pool, value, 1);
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
    ngx_healthcheck_http_main_t *hmc = ngx_http_cycle_get_module_main_conf(cycle, ngx_http_healthcheck_module);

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

/* ==================== STREAM CONTEXT ==================== */

ngx_module_t ngx_stream_healthcheck_module;

static void
ngx_stream_shm_on_walk(void *walk_ctx, ngx_hc_peer_cb_pt cb, void *cb_data)
{
    ngx_hc_peer_ref_t ref = {0};
    ref.interval = 5000;
    ngx_healthcheck_stream_main_t *hmc = walk_ctx;

    ngx_rbtree_node_t *rbnode = hmc->upstreams_hcs.root == hmc->upstreams_hcs.sentinel ? NULL :
            ngx_rbtree_min(hmc->upstreams_hcs.root, hmc->upstreams_hcs.sentinel);

    for (; rbnode; rbnode = ngx_rbtree_next(&hmc->upstreams_hcs, rbnode)) {
        ngx_log_error(NGX_LOG_WARN, ngx_cycle->log, 0,
                "-> STREAM upstream name \"%V\"", &((ngx_stream_upstream_srv_conf_t *) rbnode->key)->host);

        ngx_stream_upstream_srv_conf_t  *usc = (ngx_stream_upstream_srv_conf_t *) rbnode->key;
        ngx_stream_upstream_rr_peers_t  *peers;
        ngx_stream_upstream_rr_peer_t   *peer;

        peers = usc->peer.data;
        if (peers == NULL) {
            return;
        }
#if (NGX_STREAM_UPSTREAM_ZONE)
        if (usc->shm_zone) {
            ngx_stream_upstream_rr_peers_rlock(peers);
        }
#endif
        ref.name = &usc->host;
        ref.upstream = usc;

        for (peer = peers->peer; peer; peer = peer->next) {
            ref.sockaddr = peer->sockaddr;
            ref.socklen = peer->socklen;
            cb(&ref, cb_data);
        }

        if (peers->next) {
            for (peer = peers->next->peer; peer; peer = peer->next) {
                ref.sockaddr = peer->sockaddr;
                ref.socklen = peer->socklen;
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
ngx_stream_shm_on_healthcheck(ngx_hc_shm_ctx_t *ctx, ngx_slab_pool_t *pool, ngx_hc_peer_t *value)
{
    u_char      buf[NGX_SOCKADDR_STRLEN];
    ngx_uint_t  len = ngx_sock_ntop((struct sockaddr *) &value->sockaddr,
                                     value->socklen, buf, sizeof(buf), 1);

    ngx_healthcheck_stream_main_t  *hmc =
            ngx_stream_cycle_get_module_main_conf(ngx_cycle, ngx_stream_healthcheck_module);
    ngx_stream_upstream_srv_conf_t *usc = value->upstream;
    ngx_array_t *healthchecks           = ngx_healthcheck_uphc_lookup(&hmc->upstreams_hcs, usc);

    ngx_log_error(NGX_LOG_EMERG, ngx_cycle->log, 0, "stream on_healthcheck: \"%*s\", upstream: \"%V\" (%ui)",
            len, buf, &usc->host, healthchecks->nelts);

    ngx_hc_check_finished(ctx, pool, value, 1);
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
    ngx_healthcheck_stream_main_t *hmc = ngx_stream_cycle_get_module_main_conf(cycle, ngx_stream_healthcheck_module);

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
    ngx_healthcheck_stream_main_t *mc = ngx_stream_cycle_get_module_main_conf(cycle, ngx_stream_healthcheck_module);
    ngx_ssl_cleanup_ctx(&mc->ssl);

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
