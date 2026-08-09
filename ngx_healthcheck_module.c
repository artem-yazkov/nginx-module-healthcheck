#include "ngx_healthcheck_conf.h"
#include "ngx_healthcheck_requests.h"



/* ==================== HTTP CONTEXT ==================== */

ngx_module_t ngx_http_healthcheck_module;

void ngx_http_healthcheck_add_peer(
        ngx_conf_t *cf, ngx_http_upstream_srv_conf_t *us, ngx_http_upstream_rr_peer_t *peer)
{
    ngx_healthcheck_http_main_t *hmc = ngx_http_conf_get_module_main_conf(cf, ngx_http_healthcheck_module);

    if (hmc && hmc->shm && hmc->shm->data && hmc->shm->shm.addr) {
        ngx_hc_shm_ctx_t *ctx  = hmc->shm->data;
        ngx_slab_pool_t  *pool = (ngx_slab_pool_t *) hmc->shm->shm.addr;

        ngx_hc_peer_ref_t ref = {
            .name     = &us->host,
            .sockaddr =  peer->sockaddr,
            .socklen  =  peer->socklen
        };
        ngx_hc_add_peer(ctx, pool, &ref);
    }
}


ngx_uint_t ngx_http_healthcheck_is_peer_down(
        ngx_http_upstream_rr_peers_t *peers, ngx_http_upstream_rr_peer_t *peer)
{
    return 0;
}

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
ngx_http_shm_on_healthcheck(ngx_hc_shm_ctx_t *ctx, ngx_slab_pool_t *pool, ngx_hc_peer_t *value)
{
    u_char      buf[NGX_SOCKADDR_STRLEN];
    ngx_uint_t  len = ngx_sock_ntop((struct sockaddr *) &value->sockaddr,
                                     value->socklen, buf, sizeof(buf), 1);

    ngx_log_error(NGX_LOG_EMERG, ngx_cycle->log, 0, "http on_healthcheck: \"%*s\"", len, buf);

    ngx_hc_check_finished(ctx, pool, value, 1);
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


#if 0
//    ngx_int_t rr = ngx_array_init(&mc->reqmngs, cycle->pool, 16, sizeof(ngx_healthcheck_reqmng_t *));
//    if (rr != NGX_OK) {
//        ngx_log_error(NGX_LOG_EMERG, cycle->log, 0, "ngx_array_init failed");
//        return NGX_ERROR;
//    }

    /* ============ */

    ngx_healthcheck_reqmng_conf_t reqmng_conf = {
        .cycle       = cycle,
        .ssl         = &hmc->ssl,
        .module_type = NGX_HTTP_MODULE,
        .proto_type  = NGX_HEALTHCHECK_PROTO_UDP
    };
    char *addr = NULL;
    switch (reqmng_conf.proto_type) {
        case NGX_HEALTHCHECK_PROTO_UDP:
            addr = "127.0.0.1:9998";    break;
        case NGX_HEALTHCHECK_PROTO_TCP:
            addr = "127.0.0.1:9090";    break;
        case NGX_HEALTHCHECK_PROTO_TLS:
            addr = "127.0.0.1:4443";    break;
        case NGX_HEALTHCHECK_PROTO_HTTP:
            addr = "127.0.0.1:8080";    break;
        case NGX_HEALTHCHECK_PROTO_HTTPS:
            addr = "127.0.0.1:8443";    break;
        case NGX_HEALTHCHECK_PROTO_GRPC:
            addr = "127.0.0.1:50051";   break;
        case NGX_HEALTHCHECK_PROTO_GRPCS:
            addr = "127.0.0.1:50053";   break;
        default:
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

    /* ============ */

    ngx_healthcheck_reqmng_t **reqmng = ngx_array_push(&hmc->reqmngs);
    if (!reqmng) {
        ngx_log_error(NGX_LOG_EMERG, cycle->log, 0, "memory allocation error on ngx_http_healthcheck_init_process processing");
    }
    if (ngx_healthcheck_reqmng_init(reqmng, &reqmng_conf) != NGX_OK) {
        return NGX_ERROR;
    }
#endif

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

void ngx_stream_healthcheck_add_peer(
        ngx_conf_t *cf, ngx_stream_upstream_srv_conf_t *us, ngx_stream_upstream_rr_peer_t *peer)
{
    ngx_healthcheck_stream_main_t *hmc = ngx_stream_conf_get_module_main_conf(cf, ngx_stream_healthcheck_module);

    if (hmc && hmc->shm && hmc->shm->data && hmc->shm->shm.addr) {
        ngx_hc_shm_ctx_t *ctx  = hmc->shm->data;
        ngx_slab_pool_t  *pool = (ngx_slab_pool_t *) hmc->shm->shm.addr;

        ngx_hc_peer_ref_t ref = {
            .name     = &us->host,
            .sockaddr =  peer->sockaddr,
            .socklen  =  peer->socklen
        };
        ngx_hc_add_peer(ctx, pool, &ref);
    }
}


ngx_uint_t ngx_stream_healthcheck_is_peer_down(
        ngx_stream_upstream_rr_peers_t *peers, ngx_stream_upstream_rr_peer_t *peer)
{
    return 0;
}

static void
ngx_stream_shm_walk(void *walk_ctx, ngx_hc_peer_cb_pt cb, void *cb_data)
{
    ngx_log_error(NGX_LOG_EMERG, ngx_cycle->log, 0, "ngx_stream_shm_walk");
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

    ngx_log_error(NGX_LOG_EMERG, ngx_cycle->log, 0, "stream on_healthcheck: \"%*s\"", len, buf);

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
        .on_walk        = ngx_stream_shm_walk,
        .walk_ctx       = hmc,
        .on_healthcheck = ngx_stream_shm_on_healthcheck
    };
    //ngx_hc_start_timers(cycle, &hmc->shm_run);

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
