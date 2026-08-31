#include "ngx_healthcheck_conf.h"
#include "ngx_healthcheck_requests.h"



/* ==================== HTTP CONTEXT ==================== */

ngx_module_t ngx_http_healthcheck_module;
ngx_module_t ngx_stream_healthcheck_module;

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

        hcs = ngx_healthcheck_uphc_lookup(&hmc->upstreams_hcs, usc);
        if (hcs == NULL || hcs->nelts == 0) {
            continue;
        }

        ref.name     = &usc->host;
        ref.upstream = usc;

        for (ngx_uint_t ihc = 0; ihc < hcs->nelts; ihc++) {
            ngx_healthcheck_http_hc_t *hc =
                ((ngx_healthcheck_http_hc_t **) hcs->elts)[ihc];

            ref.interval  = 5000;
            ref.jitter    = 0;
            ref.fails     = 1;
            ref.passes    = 1;
            ref.mandatory = 0;
            ref.hc_id     = ihc;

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

        /* Primary and backup are separate rr_peers_t with separate rwlocks. */
#if (NGX_HTTP_UPSTREAM_ZONE)
        if (usc->shm_zone) {
            ngx_http_upstream_rr_peers_rlock(peers);
        }
#endif
        for (peer = peers->peer; peer; peer = peer->next) {
            ref.sockaddr = peer->sockaddr;
            ref.socklen  = peer->socklen;
            cb(&ref, cb_data);
        }
#if (NGX_HTTP_UPSTREAM_ZONE)
        if (usc->shm_zone) {
            ngx_http_upstream_rr_peers_unlock(peers);
        }
#endif

        if (peers->next) {
#if (NGX_HTTP_UPSTREAM_ZONE)
            if (usc->shm_zone) {
                ngx_http_upstream_rr_peers_rlock(peers->next);
            }
#endif
            for (peer = peers->next->peer; peer; peer = peer->next) {
                ref.sockaddr = peer->sockaddr;
                ref.socklen  = peer->socklen;
                cb(&ref, cb_data);
            }
#if (NGX_HTTP_UPSTREAM_ZONE)
            if (usc->shm_zone) {
                ngx_http_upstream_rr_peers_unlock(peers->next);
            }
#endif
        }
        } /* ihc */
    }
}

static void
ngx_http_reqmng_on_complete(ngx_healthcheck_reqmng_info_t *info)
{
    ngx_log_debug(NGX_LOG_DEBUG_HTTP, ngx_cycle->log, 0,
                  "ngx_http_reqmng_on_complete:: result: %i", info->result);
    ngx_hc_check_finished(info->u_data_ctx, info->u_data_pool, info->u_data,
                          info->result == NGX_OK, info->rt_msec);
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
        ngx_hc_check_finished(ctx, pool, value, 0, NGX_HC_RT_NONE);
        return;
    }

    /* SHM peer never stores process-local upstream pointer.
     * Recover the upstream name from the hash node and look up HCs by name. */
    uname = ngx_hc_peer_upstream_name(value);
    if (uname == NULL) {
        ngx_log_error(NGX_LOG_ERR, ngx_cycle->log, 0,
                      "http on_healthcheck: peer has no upstream name");
        ngx_hc_check_finished(ctx, pool, value, 0, NGX_HC_RT_NONE);
        return;
    }

    healthchecks = ngx_healthcheck_uphc_lookup_by_name(&hmc->upstreams_hcs, uname, 1);
    if (healthchecks == NULL || healthchecks->nelts == 0) {
        ngx_log_error(NGX_LOG_ERR, ngx_cycle->log, 0,
                      "http on_healthcheck: no HC config for upstream \"%V\"", uname);
        ngx_hc_check_finished(ctx, pool, value, 0, NGX_HC_RT_NONE);
        return;
    }

    hc = NULL;
    {
        ngx_uint_t  i;

        for (i = 0; i < healthchecks->nelts; i++) {
            ngx_healthcheck_http_hc_t *cand =
                ((ngx_healthcheck_http_hc_t **) healthchecks->elts)[i];

            if (cand && cand->hc_id == value->hc_id) {
                hc = cand;
                break;
            }
        }
    }
    if (hc == NULL) {
        ngx_log_error(NGX_LOG_ERR, ngx_cycle->log, 0,
                      "http on_healthcheck: no HC id=%ui for upstream \"%V\"",
                      value->hc_id, uname);
        ngx_hc_check_finished(ctx, pool, value, 0, NGX_HC_RT_NONE);
        return;
    }

    ngx_log_debug(NGX_LOG_DEBUG_HTTP, ngx_cycle->log, 0,
                  "http on_healthcheck: \"%*s\", upstream: \"%V\" (hcs=%ui hc=%ui)",
                  len, buf, uname, healthchecks->nelts, value->hc_id);

    {
        ngx_healthcheck_reqmng_request_t request = {
            .module_type     = NGX_HTTP_MODULE,
            .cycle           = (ngx_cycle_t *) ngx_cycle,
            .ssl             = &hmc->ssl,
            .hc_http         = hc,
            .hc_stream       = NULL,
            .sockaddr        = (struct sockaddr *) &value->sockaddr,
            .socklen         = value->socklen,
            .on_complete     = ngx_http_reqmng_on_complete,
            .u_data_ctx      = ctx,
            .u_data_pool     = pool,
            .u_data          = value,
            .zone_epoch      = hmc->shm_run.epoch,
            .zone_epoch_slot = &hmc->shm_run.epoch,
        };

        rc = ngx_healthcheck_reqmng_sent(&reqmng, &request);
        if (rc != NGX_OK) {
            /* probe failed to start -> still must drop the claim ref */
            ngx_hc_check_finished(ctx, pool, value, 0, NGX_HC_RT_NONE);
        }
    }
}

#if (NGX_HEALTHCHECK_STRESS)

/* ==================== STRESS TEST HANDLERS ==================== */

/*
 * Map sequential index to IPv4 in 127.0.0.0/8:
 *   idx 1 -> 127.0.0.1
 *   idx 2 -> 127.0.0.2
 *   ...
 * Port is fixed at 8080.
 */
static void
ngx_hc_stress_idx_to_addr(ngx_uint_t idx, struct sockaddr_in *sin)
{
    ngx_memzero(sin, sizeof(*sin));
    sin->sin_family = AF_INET;
    sin->sin_port   = htons(8080);
    /* keep the top octet at 127; use the low 24 bits of idx */
    sin->sin_addr.s_addr = htonl(0x7F000000u | (idx & 0x00FFFFFFu));
}


typedef struct {
    ngx_event_t        ev;
    ngx_hc_shm_ctx_t  *ctx;
    ngx_slab_pool_t   *pool;
    ngx_hc_peer_t     *peer;
    ngx_uint_t         zone_epoch;
    ngx_uint_t        *zone_epoch_slot;
    ngx_msec_t         rt_start;
} ngx_hc_stress_probe_t;


static void
ngx_hc_stress_probe_handler(ngx_event_t *ev)
{
    ngx_hc_stress_probe_t *p = ev->data;

    if (p->zone_epoch == 0
        || p->zone_epoch_slot == NULL
        || *p->zone_epoch_slot != p->zone_epoch)
    {
        ngx_free(p);
        return;
    }

    /* always report success: the goal is SHM path load, not rise/fall logic */
    {
        ngx_msec_t  now = ngx_current_msec;
        ngx_msec_t  rt;

        rt = (now >= p->rt_start) ? (now - p->rt_start) : 0;
        ngx_hc_check_finished(p->ctx, p->pool, p->peer, 1, rt);
    }
    ngx_free(p);
}


/*
 * Shared walk body used by both HTTP and stream stress handlers.
 * st must remain valid for the lifetime of the process (lives in main conf).
 */
static void
ngx_hc_stress_on_walk(ngx_hc_stress_conf_t *st,
                      ngx_hc_peer_cb_pt cb, void *cb_data)
{
    ngx_hc_peer_ref_t   ref = {0};
    struct sockaddr_in  sa;
    ngx_uint_t         *idxs;
    ngx_uint_t          i, n, overlap_n, new_n;

    n = st->peers;
    if (n == 0) {
        return;
    }

    idxs = ngx_alloc(n * sizeof(ngx_uint_t), ngx_cycle->log);
    if (idxs == NULL) {
        return;
    }

    /* ensure persistent storage for the previous batch indices */
    if (st->prev_idxs == NULL) {
        st->prev_idxs = ngx_alloc(n * sizeof(ngx_uint_t), ngx_cycle->log);
        if (st->prev_idxs == NULL) {
            ngx_free(idxs);
            return;
        }
        st->prev_count = 0;
    }

    overlap_n = (n * st->overlap) / 100;
    if (overlap_n > st->prev_count) {
        overlap_n = st->prev_count;
    }
    new_n = n - overlap_n;

    /* reuse first overlap_n indices from the previous batch */
    for (i = 0; i < overlap_n; i++) {
        idxs[i] = st->prev_idxs[i];
    }

    /* append brand-new sequential addresses */
    for (i = 0; i < new_n; i++) {
        idxs[overlap_n + i] = st->next_idx++;
        if (st->next_idx == 0) {
            /* wrap low 24 bits; skip 0 so we never emit 127.0.0.0 */
            st->next_idx = 1;
        }
    }

    ref.name     = &st->upstream_name;
    ref.upstream = NULL;
    ref.interval = st->interval;
    ref.jitter   = 0;
    ref.fails    = 1;
    ref.passes   = 1;
    ref.sockaddr = (struct sockaddr *) &sa;
    ref.socklen  = sizeof(sa);

    for (i = 0; i < n; i++) {
        ngx_hc_stress_idx_to_addr(idxs[i], &sa);
        cb(&ref, cb_data);
    }

    /* save current batch as the next "previous" window */
    ngx_memcpy(st->prev_idxs, idxs, n * sizeof(ngx_uint_t));
    st->prev_count = n;

    ngx_free(idxs);

    ngx_log_error(NGX_LOG_INFO, ngx_cycle->log, 0,
                  "hc stress walk: peers=%ui overlap=%ui new=%ui next_idx=%ui",
                  n, overlap_n, new_n, st->next_idx);
}


static void
ngx_hc_stress_on_healthcheck(ngx_hc_shm_ctx_t *ctx, ngx_slab_pool_t *pool,
                             ngx_hc_peer_t *value, ngx_msec_t delay,
                             ngx_uint_t epoch, ngx_uint_t *epoch_slot)
{
    ngx_hc_stress_probe_t *p;

    if (value == NULL) {
        return;
    }

    if (delay == 0) {
        delay = 50;
    }

    p = ngx_calloc(sizeof(ngx_hc_stress_probe_t), ngx_cycle->log);
    if (p == NULL) {
        /* probe failed to start: still must drop the claim ref */
        ngx_hc_check_finished(ctx, pool, value, 0, NGX_HC_RT_NONE);
        return;
    }

    p->ctx  = ctx;
    p->pool = pool;
    p->peer = value;
    p->zone_epoch = epoch;
    p->zone_epoch_slot = epoch_slot;

    p->ev.handler = ngx_hc_stress_probe_handler;
    p->ev.data    = p;
    p->ev.log     = ngx_cycle->log;
    p->rt_start   = ngx_current_msec;

    ngx_add_timer(&p->ev, delay);
}


static void
ngx_http_shm_on_walk_stress(void *walk_ctx, ngx_hc_peer_cb_pt cb, void *cb_data)
{
    ngx_healthcheck_http_main_t *hmc = walk_ctx;
    ngx_hc_stress_on_walk(&hmc->stress, cb, cb_data);
}


static void
ngx_http_shm_on_healthcheck_stress(ngx_hc_shm_ctx_t *ctx, ngx_slab_pool_t *pool,
                                   ngx_hc_peer_t *value)
{
    ngx_healthcheck_http_main_t *hmc;
    ngx_msec_t                   delay = 50;
    ngx_uint_t                   epoch = 0;
    ngx_uint_t                  *slot = NULL;

    hmc = ngx_http_cycle_get_module_main_conf(ngx_cycle, ngx_http_healthcheck_module);
    if (hmc) {
        delay = hmc->stress.delay;
        epoch = hmc->shm_run.epoch;
        slot  = &hmc->shm_run.epoch;
    }

    ngx_hc_stress_on_healthcheck(ctx, pool, value, delay, epoch, slot);
}


static void
ngx_stream_shm_on_walk_stress(void *walk_ctx, ngx_hc_peer_cb_pt cb, void *cb_data)
{
    ngx_healthcheck_stream_main_t *hmc = walk_ctx;
    ngx_hc_stress_on_walk(&hmc->stress, cb, cb_data);
}


static void
ngx_stream_shm_on_healthcheck_stress(ngx_hc_shm_ctx_t *ctx, ngx_slab_pool_t *pool,
                                     ngx_hc_peer_t *value)
{
    ngx_healthcheck_stream_main_t *hmc;
    ngx_msec_t                     delay = 50;
    ngx_uint_t                     epoch = 0;
    ngx_uint_t                    *slot = NULL;

    hmc = ngx_stream_cycle_get_module_main_conf(ngx_cycle,
                                               ngx_stream_healthcheck_module);
    if (hmc) {
        delay = hmc->stress.delay;
        epoch = hmc->shm_run.epoch;
        slot  = &hmc->shm_run.epoch;
    }

    ngx_hc_stress_on_healthcheck(ctx, pool, value, delay, epoch, slot);
}

#endif /* NGX_HEALTHCHECK_STRESS */


/* ==================== HTTP MODULE CALLBACKS ==================== */

static ngx_int_t
ngx_http_healthcheck_init_process(ngx_cycle_t *cycle)
{
    ngx_healthcheck_http_main_t *hmc =
        ngx_http_cycle_get_module_main_conf(cycle, ngx_http_healthcheck_module);

#if (NGX_HEALTHCHECK_STRESS)
    if (hmc && hmc->stress_enabled && hmc->shm) {
        /*
         * Stress mode is exclusive: real probe handlers are not used.
         * SSL is not required.
         */
        hmc->shm_run = (ngx_hc_run_t) {
            .zone           = hmc->shm,
            .on_walk        = ngx_http_shm_on_walk_stress,
            .walk_ctx       = hmc,
            .on_healthcheck = ngx_http_shm_on_healthcheck_stress
        };
        ngx_hc_start_timers(cycle, &hmc->shm_run);

        ngx_log_error(NGX_LOG_NOTICE, cycle->log, 0,
                      "http healthcheck stress mode enabled: "
                      "peers=%ui delay=%M overlap=%ui interval=%M",
                      hmc->stress.peers, hmc->stress.delay,
                      hmc->stress.overlap, hmc->stress.interval);
        return NGX_OK;
    }
#endif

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
    ngx_healthcheck_http_main_t *hmc =
        ngx_http_cycle_get_module_main_conf(cycle, ngx_http_healthcheck_module);

    if (hmc == NULL) {
        return;
    }

    /* epoch=0: late callbacks skip SHM; do not close probe conns here */
    ngx_hc_stop_run(&hmc->shm_run);

    if (hmc->healthchecks.nelts) {
        ngx_ssl_cleanup_ctx(&hmc->ssl);
    }
}

/* ==================== STREAM CONTEXT ==================== */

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

        hcs = ngx_healthcheck_uphc_lookup(&hmc->upstreams_hcs, usc);
        if (hcs == NULL || hcs->nelts == 0) {
            continue;
        }

        ref.name     = &usc->host;
        ref.upstream = usc;

        for (ngx_uint_t ihc = 0; ihc < hcs->nelts; ihc++) {
            ngx_healthcheck_stream_hc_t *hc =
                ((ngx_healthcheck_stream_hc_t **) hcs->elts)[ihc];

            ref.interval  = 5000;
            ref.jitter    = 0;
            ref.fails     = 1;
            ref.passes    = 1;
            ref.mandatory = 0;
            ref.hc_id     = ihc;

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

        /* Primary and backup are separate rr_peers_t with separate rwlocks. */
#if (NGX_STREAM_UPSTREAM_ZONE)
        if (usc->shm_zone) {
            ngx_stream_upstream_rr_peers_rlock(peers);
        }
#endif
        for (peer = peers->peer; peer; peer = peer->next) {
            ref.sockaddr = peer->sockaddr;
            ref.socklen  = peer->socklen;
            cb(&ref, cb_data);
        }
#if (NGX_STREAM_UPSTREAM_ZONE)
        if (usc->shm_zone) {
            ngx_stream_upstream_rr_peers_unlock(peers);
        }
#endif

        if (peers->next) {
#if (NGX_STREAM_UPSTREAM_ZONE)
            if (usc->shm_zone) {
                ngx_stream_upstream_rr_peers_rlock(peers->next);
            }
#endif
            for (peer = peers->next->peer; peer; peer = peer->next) {
                ref.sockaddr = peer->sockaddr;
                ref.socklen  = peer->socklen;
                cb(&ref, cb_data);
            }
#if (NGX_STREAM_UPSTREAM_ZONE)
            if (usc->shm_zone) {
                ngx_stream_upstream_rr_peers_unlock(peers->next);
            }
#endif
        }
        } /* ihc */
    }
}

static void
ngx_stream_reqmng_on_complete(ngx_healthcheck_reqmng_info_t *info)
{
    ngx_log_debug(NGX_LOG_DEBUG_STREAM, ngx_cycle->log, 0,
                  "ngx_stream_reqmng_on_complete:: result: %i", info->result);
    ngx_hc_check_finished(info->u_data_ctx, info->u_data_pool, info->u_data,
                          info->result == NGX_OK, info->rt_msec);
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
        ngx_hc_check_finished(ctx, pool, value, 0, NGX_HC_RT_NONE);
        return;
    }

    uname = ngx_hc_peer_upstream_name(value);
    if (uname == NULL) {
        ngx_log_error(NGX_LOG_ERR, ngx_cycle->log, 0,
                      "stream on_healthcheck: peer has no upstream name");
        ngx_hc_check_finished(ctx, pool, value, 0, NGX_HC_RT_NONE);
        return;
    }

    healthchecks = ngx_healthcheck_uphc_lookup_by_name(&hmc->upstreams_hcs, uname, 0);
    if (healthchecks == NULL || healthchecks->nelts == 0) {
        ngx_log_error(NGX_LOG_ERR, ngx_cycle->log, 0,
                      "stream on_healthcheck: no HC config for upstream \"%V\"", uname);
        ngx_hc_check_finished(ctx, pool, value, 0, NGX_HC_RT_NONE);
        return;
    }

    hc = NULL;
    {
        ngx_uint_t  i;

        for (i = 0; i < healthchecks->nelts; i++) {
            ngx_healthcheck_stream_hc_t *cand =
                ((ngx_healthcheck_stream_hc_t **) healthchecks->elts)[i];

            if (cand && cand->hc_id == value->hc_id) {
                hc = cand;
                break;
            }
        }
    }
    if (hc == NULL) {
        ngx_log_error(NGX_LOG_ERR, ngx_cycle->log, 0,
                      "stream on_healthcheck: no HC id=%ui for upstream \"%V\"",
                      value->hc_id, uname);
        ngx_hc_check_finished(ctx, pool, value, 0, NGX_HC_RT_NONE);
        return;
    }

    ngx_log_debug(NGX_LOG_DEBUG_STREAM, ngx_cycle->log, 0,
                  "stream on_healthcheck: \"%*s\", upstream: \"%V\" (hcs=%ui hc=%ui)",
                  len, buf, uname, healthchecks->nelts, value->hc_id);

    {
        ngx_healthcheck_reqmng_request_t request = {
            .module_type     = NGX_STREAM_MODULE,
            .cycle           = (ngx_cycle_t *) ngx_cycle,
            .ssl             = &hmc->ssl,
            .hc_http         = NULL,
            .hc_stream       = hc,
            .sockaddr        = (struct sockaddr *) &value->sockaddr,
            .socklen         = value->socklen,
            .on_complete     = ngx_stream_reqmng_on_complete,
            .u_data_ctx      = ctx,
            .u_data_pool     = pool,
            .u_data          = value,
            .zone_epoch      = hmc->shm_run.epoch,
            .zone_epoch_slot = &hmc->shm_run.epoch,
        };

        rc = ngx_healthcheck_reqmng_sent(&reqmng, &request);
        if (rc != NGX_OK) {
            ngx_hc_check_finished(ctx, pool, value, 0, NGX_HC_RT_NONE);
        }
    }
}

/* ==================== STREAM MODULE CALLBACKS ==================== */

static ngx_int_t
ngx_stream_healthcheck_init_process(ngx_cycle_t *cycle)
{
    ngx_healthcheck_stream_main_t *hmc =
        ngx_stream_cycle_get_module_main_conf(cycle, ngx_stream_healthcheck_module);

#if (NGX_HEALTHCHECK_STRESS)
    if (hmc && hmc->stress_enabled && hmc->shm) {
        hmc->shm_run = (ngx_hc_run_t) {
            .zone           = hmc->shm,
            .on_walk        = ngx_stream_shm_on_walk_stress,
            .walk_ctx       = hmc,
            .on_healthcheck = ngx_stream_shm_on_healthcheck_stress
        };
        ngx_hc_start_timers(cycle, &hmc->shm_run);

        ngx_log_error(NGX_LOG_NOTICE, cycle->log, 0,
                      "stream healthcheck stress mode enabled: "
                      "peers=%ui delay=%M overlap=%ui interval=%M",
                      hmc->stress.peers, hmc->stress.delay,
                      hmc->stress.overlap, hmc->stress.interval);
        return NGX_OK;
    }
#endif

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
    ngx_healthcheck_stream_main_t *hmc =
        ngx_stream_cycle_get_module_main_conf(cycle, ngx_stream_healthcheck_module);

    if (hmc == NULL) {
        return;
    }

    ngx_hc_stop_run(&hmc->shm_run);

    if (hmc->healthchecks.nelts) {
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
