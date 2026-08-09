#ifndef NGX_HEALTHCHECK_SHM_H
#define NGX_HEALTHCHECK_SHM_H

//#include "ngx_healthcheck_conf.h"


/*
 * ============================================================================
 * ngx_hc_core.h – public API of the healthcheck shared-memory core
 * ============================================================================
 */

#ifndef _NGX_HC_CORE_H_INCLUDED_
#define _NGX_HC_CORE_H_INCLUDED_

#include <ngx_config.h>
#include <ngx_core.h>
#include <ngx_http.h>
#include <ngx_http_upstream.h>
#include <ngx_stream.h>
#include <ngx_stream_upstream.h>
#include <ngx_regex.h>
#include <ngx_event_openssl.h>

typedef struct ngx_hc_value_s    ngx_hc_value_t;
typedef struct ngx_hc_shm_ctx_s  ngx_hc_shm_ctx_t;

/*
 * Per-peer health and scheduling state (lives in slab, pointed from hash).
 */
struct ngx_hc_value_s {
    ngx_atomic_t             down;
    ngx_uint_t               rise_count;
    ngx_uint_t               fall_count;
    ngx_msec_t               access_time;

    ngx_pid_t                owner;
    ngx_msec_t               owner_time;

    ngx_msec_t               next_check;
    ngx_msec_t               interval;

    ngx_rbtree_node_t       *timer_node;
    ngx_uint_t               generation;

    struct sockaddr_storage  sockaddr;
    socklen_t                socklen;
};

/*
 * One peer description passed from HTTP/stream modules into the core.
 * name/sockaddr must remain valid for the duration of the callback.
 */
typedef struct {
    ngx_str_t               *name;
    struct sockaddr         *sockaddr;
    socklen_t                socklen;
    ngx_msec_t               interval;   /* 0 - default */
} ngx_hc_peer_ref_t;

typedef void (*ngx_hc_peer_cb_pt)(ngx_hc_peer_ref_t *peer, void *data);
typedef void (*ngx_hc_peer_walk_pt)(void *walk_ctx,
                                    ngx_hc_peer_cb_pt cb,
                                    void *cb_data);

/*
 * Process-local runtime: one instance per module (http / stream).
 * Holds zone, walk callback and the two timers.
 */
typedef struct {
    ngx_shm_zone_t         *zone;
    ngx_hc_peer_walk_pt     walk;
    void                   *walk_ctx;
    ngx_event_t             check_ev;
    ngx_event_t             reconcile_ev;
} ngx_hc_run_t;

/* Zone init callback for ngx_shared_memory_add(). */
ngx_int_t        ngx_hc_init_zone(ngx_shm_zone_t *zone, void *data);

/* Arm check + reconcile timers for this run (call once per worker). */
void             ngx_hc_start_timers(ngx_cycle_t *cycle, ngx_hc_run_t *run);

/* Insert or refresh a peer (e.g. after resolve). */
ngx_hc_value_t  *ngx_hc_add_peer(ngx_hc_shm_ctx_t *ctx, ngx_slab_pool_t *pool,
                                 ngx_hc_peer_ref_t *peer);

/* Lookup peer state by upstream name + sockaddr. */
ngx_hc_value_t  *ngx_hc_lookup(ngx_hc_shm_ctx_t *ctx, ngx_str_t *name,
                               struct sockaddr *sa, socklen_t socklen);

/* Called when an async probe finishes (ok != 0 means success). */
void             ngx_hc_check_finished(ngx_hc_shm_ctx_t *ctx,
                                       ngx_slab_pool_t *pool,
                                       ngx_hc_value_t *value,
                                       ngx_int_t ok);

/*
 * Start async network probe. Implemented by the module / probe layer;
 * must not hold any hc mutex.
 */
void             ngx_hc_start_check(ngx_hc_shm_ctx_t *ctx,
                                    ngx_slab_pool_t *pool,
                                    ngx_hc_value_t *value);

/*
 * Must be >= longest probe duration (connect+I/O+timeout).
 * Used when reclaiming peers from a dead worker.
 */
#ifndef NGX_HC_CHECK_TIMEOUT
#define NGX_HC_CHECK_TIMEOUT  10000   /* 10s – match your probe timeout */
#endif

#define NGX_HC_OWNER_TIMEOUT  (NGX_HC_CHECK_TIMEOUT + 2000)

#endif /* _NGX_HC_CORE_H_INCLUDED_ */


#endif
