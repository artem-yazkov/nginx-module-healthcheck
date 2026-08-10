#ifndef NGX_HEALTHCHECK_SHM_H
#define NGX_HEALTHCHECK_SHM_H

#include <ngx_config.h>
#include <ngx_core.h>
#include <ngx_http.h>
#include <ngx_http_upstream.h>
#include <ngx_stream.h>
#include <ngx_stream_upstream.h>
#include <ngx_regex.h>
#include <ngx_event_openssl.h>

typedef struct ngx_hc_shm_ctx_s ngx_hc_shm_ctx_t;

/* per-peer health and scheduling state (lives in slab, pointed from hash) */
typedef struct ngx_hc_peer_s {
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
    void                    *upstream;
} ngx_hc_peer_t;

/* one peer description passed from HTTP/stream modules into the core *
 * name/sockaddr must remain valid for the duration of the callback   */
typedef struct {
    ngx_str_t            *name;
    struct sockaddr      *sockaddr;
    socklen_t             socklen;
    void                 *upstream;
    ngx_msec_t            interval;
} ngx_hc_peer_ref_t;

typedef void (*ngx_hc_peer_cb_pt)(ngx_hc_peer_ref_t *peer_ref, void *data);
typedef void (*ngx_hc_peer_walk_pt)(void *walk_ctx,
                                    ngx_hc_peer_cb_pt cb,
                                    void *cb_data);

typedef void (*ngx_hc_start_check_pt)(ngx_hc_shm_ctx_t *ctx,
                                      ngx_slab_pool_t  *pool,
                                      ngx_hc_peer_t    *peer);

/* process-local runtime: one instance per module (http / stream)    *
 * holds zone, walk callback and the two timers                      */
typedef struct {
    ngx_shm_zone_t          *zone;
    ngx_hc_peer_walk_pt      on_walk;
    void                    *walk_ctx;
    ngx_hc_start_check_pt    on_healthcheck;
    ngx_event_t              check_ev;
    ngx_event_t              reconcile_ev;
} ngx_hc_run_t;

/* zone init callback for ngx_shared_memory_add()                    */
ngx_int_t        ngx_hc_init_zone(ngx_shm_zone_t *zone, void *data);

/* arm check + reconcile timers for this run (call once per worker). */
void             ngx_hc_start_timers(ngx_cycle_t *cycle, ngx_hc_run_t *run);

/* insert or refresh a peer (e.g. after resolve)                     */
ngx_hc_peer_t  *ngx_hc_add_peer(ngx_hc_shm_ctx_t *ctx, ngx_slab_pool_t *pool,
                                 ngx_hc_peer_ref_t *peer_ref);

/* lookup peer state by upstream name + sockaddr                     */
ngx_hc_peer_t  *ngx_hc_lookup(ngx_hc_shm_ctx_t *ctx, ngx_str_t *name,
                               struct sockaddr *sa, socklen_t socklen);

/* called when an async probe finishes (ok != 0 means success)       */
void             ngx_hc_check_finished(ngx_hc_shm_ctx_t *ctx,
                                       ngx_slab_pool_t  *pool,
                                       ngx_hc_peer_t    *peer,
                                       ngx_int_t         ok);

/* start async network probe. Implemented by the module / probe layer *
 * must not hold any hc mutex                                         */
void             ngx_hc_start_check(ngx_hc_shm_ctx_t *ctx,
                                    ngx_slab_pool_t  *pool,
                                    ngx_hc_peer_t    *peer);

/* must be >= longest probe duration (connect+I/O+timeout).           *
 * used when reclaiming peers from a dead worker                      */
#define NGX_HC_CHECK_TIMEOUT  10000

#define NGX_HC_OWNER_TIMEOUT  (NGX_HC_CHECK_TIMEOUT + 2000)

#endif
