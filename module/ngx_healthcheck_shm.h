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
    ngx_uint_t               rise_count;    /* consecutive successful probes */
    ngx_uint_t               fall_count;    /* consecutive failed probes */
    ngx_msec_t               access_time;
    ngx_msec_t               last_rt;       /* last probe RT, NGX_HC_RT_NONE if none */

    ngx_pid_t                owner;
    ngx_msec_t               owner_time;

    ngx_msec_t               next_check;
    ngx_msec_t               interval;     /* from health_check interval= */
    ngx_msec_t               jitter;       /* from health_check jitter=   */
    ngx_uint_t               fails;        /* down after this many fails  */
    ngx_uint_t               passes;       /* up after this many passes   */
    ngx_msec_t               create_time;  /* when the peer object was allocated */

    /*
     * Recorded when a peer is first observed as stale (generation mismatch)
     * while still holding pure lookup refs.  Currently informational only:
     * pure refs are never force-cleared (to preserve the strict
     * "never free while refs > 0" invariant and avoid UAF).  Reset to 0
     * whenever the peer is re-marked as current generation.  Reserved for
     * possible future pure-ref tracking / diagnostics.
     */
    ngx_msec_t               stale_detected;

    ngx_rbtree_node_t       *timer_node;
    ngx_uint_t               generation;

    /*
     * Strong reference count (atomic).
     * - ngx_hc_lookup() / ngx_hc_add_peer() increment under the appropriate
     *   mutex(es).  Caller must pair with ngx_hc_peer_release().
     * - A successful claim in try_own also increments (probe holds a ref).
     * - ngx_hc_peer_release() and ngx_hc_check_finished() decrement.
     * - A peer is never freed while refs > 0.
     * This makes arbitrarily late check_finished safe: the object cannot
     * disappear while any probe still holds a reference.
     */
    ngx_atomic_t             refs;

    /* opaque back-pointer to the containing hash node (internal use only) */
    void                    *hash_node;

    struct sockaddr_storage  sockaddr;
    socklen_t                socklen;

    /*
     * Index of the health_check directive that owns this SHM object
     * (0 for a single check).  Identity is (upstream, sockaddr, hc_id).
     */
    ngx_uint_t               hc_id;

    /*
     * Do NOT store process-local configuration pointers here.
     * They become dangling after nginx -s reload (config is process-private).
     * The field is kept for ABI stability but is always NULL.
     * Probe implementations must obtain any needed upstream context
     * via other means (name lookup, private module data, etc.).
     */
    void                    *upstream;
} ngx_hc_peer_t;

/* one peer description passed from HTTP/stream modules into the core.
 * name/sockaddr must remain valid for the duration of the callback only.
 * The upstream pointer is NOT stored in shared memory (would dangle after
 * reload). It is available only inside the walk/add callbacks.
 *
 * interval / jitter / fails / passes / mandatory come from the health_check
 * directive and are copied into the SHM peer on mark/add.
 * Zero interval means "use default" (NGX_HC_DEFAULT_INTERVAL);
 * zero fails/passes -> 1; jitter -> 0.
 * mandatory: if set, a newly created peer starts with down=1 (unavailable
 * until it passes health checks); if unset, starts with down=0. */
typedef struct {
    ngx_str_t            *name;
    struct sockaddr      *sockaddr;
    socklen_t             socklen;
    void                 *upstream;
    ngx_msec_t            interval;
    ngx_msec_t            jitter;
    ngx_uint_t            fails;
    ngx_uint_t            passes;
    ngx_uint_t            mandatory;
    ngx_uint_t            hc_id;        /* health_check index on this upstream */
} ngx_hc_peer_ref_t;

typedef void (*ngx_hc_peer_cb_pt)(ngx_hc_peer_ref_t *peer_ref, void *data);
typedef void (*ngx_hc_peer_walk_pt)(void *walk_ctx,
                                    ngx_hc_peer_cb_pt cb,
                                    void *cb_data);

typedef void (*ngx_hc_start_check_pt)(ngx_hc_shm_ctx_t *ctx,
                                      ngx_slab_pool_t  *pool,
                                      ngx_hc_peer_t    *peer);

/* process-local runtime: one instance per module (http / stream)
 * holds zone, walk callback and the two timers */
typedef struct {
    ngx_shm_zone_t          *zone;
    ngx_hc_peer_walk_pt      on_walk;
    void                    *walk_ctx;
    ngx_hc_start_check_pt    on_healthcheck;
    ngx_event_t              check_ev;
    ngx_event_t              reconcile_ev;
    /* process-local; 0 = stopped/invalid, else probes may touch SHM */
    ngx_uint_t               epoch;
} ngx_hc_run_t;

/* zone init callback for ngx_shared_memory_add() */
ngx_int_t        ngx_hc_init_zone(ngx_shm_zone_t *zone, void *data);

/* arm check + reconcile timers for this run (call once per worker). */
void             ngx_hc_start_timers(ngx_cycle_t *cycle, ngx_hc_run_t *run);

/* stop timers and invalidate epoch (call from exit_process). */
void             ngx_hc_stop_run(ngx_hc_run_t *run);

/*
 * Process-local snapshot of the healthcheck shared zone.
 * Taken under the hash (+ timers) mutex; the struct and pointed-to
 * arrays live in the caller-provided pool.
 */
typedef enum {
    NGX_HC_SNAP_OK = 0,
    NGX_HC_SNAP_NO_ZONE,     /* zone pointer is NULL */
    NGX_HC_SNAP_NOT_INIT,    /* zone exists but ctx/hash not ready */
    NGX_HC_SNAP_BAD_HASH,
    NGX_HC_SNAP_NO_TIMERS
} ngx_hc_snap_status_t;

typedef struct {
    ngx_pid_t         pid;
    ngx_atomic_int_t  checks;
    ngx_atomic_int_t  walks;
    unsigned          probing:1;
    unsigned          reconciling:1;
} ngx_hc_snap_worker_t;

typedef struct {
    u_char            addr[NGX_SOCKADDR_STRLEN];
    ngx_uint_t        addr_len;
    ngx_str_t         upstream;     /* pool copy */
    ngx_uint_t        hc_id;
    ngx_pid_t         owner;        /* NGX_INVALID_PID if free */
    ngx_atomic_int_t  down;
    ngx_atomic_int_t  refs;
    ngx_msec_t        interval;
    ngx_msec_t        jitter;
    ngx_msec_t        last_rt;      /* NGX_HC_RT_NONE if no completed probe */
    ngx_uint_t        fall_count;
    ngx_uint_t        fails;
    ngx_uint_t        rise_count;
    ngx_uint_t        passes;
} ngx_hc_snap_peer_t;

typedef struct {
    ngx_hc_snap_status_t   status;
    ngx_str_t              zone_name;       /* pool copy */
    size_t                 size;
    size_t                 used;
    size_t                 free_est;
    ngx_atomic_int_t       peer_count;      /* SHM counter */
    size_t                 max_peers;
    ngx_uint_t             buckets;
    ngx_atomic_int_t       generation;
    ngx_uint_t             shm_generation;
    ngx_uint_t             nworkers;
    ngx_hc_snap_worker_t  *workers;
    ngx_uint_t             npeers;          /* copied peer rows */
    ngx_hc_snap_peer_t    *peers;
    ngx_uint_t             peers_omitted;   /* walked but not copied */
} ngx_hc_shm_snapshot_t;

/*
 * Build a snapshot of the zone.  Never returns NULL on a valid pool
 * (allocation failures leave peer rows empty and keep header status).
 * zone == NULL -> status NO_ZONE.
 * shm_generation is ngx_http_generation / ngx_stream_generation.
 */
ngx_hc_shm_snapshot_t *ngx_hc_shm_snapshot(ngx_pool_t *pool,
                                           ngx_shm_zone_t *zone,
                                           ngx_uint_t shm_generation);

/*
 * Insert or refresh a peer (e.g. after resolve).
 * On success increments peer->refs (atomic).  The returned pointer remains
 * valid until the matching ngx_hc_peer_release() call - same contract as
 * ngx_hc_lookup().
 */
ngx_hc_peer_t  *ngx_hc_add_peer(ngx_hc_shm_ctx_t *ctx, ngx_slab_pool_t *pool,
                                 ngx_hc_peer_ref_t *peer_ref);

/*
 * Lookup peer state by upstream name + sockaddr (takes hash lock).
 * Increments peer->refs (atomic).  The returned pointer remains valid
 * until the matching ngx_hc_peer_release() call.
 * Prefer to start a check (which claims ownership + takes another ref)
 * soon after lookup if the peer will be used for probing.
 */
ngx_hc_peer_t  *ngx_hc_lookup(ngx_hc_shm_ctx_t *ctx, ngx_str_t *name,
                               struct sockaddr *sa, socklen_t socklen);

/* Fallback lookup by sockaddr only (name ignored). Increments refs.
 * With multiple checks per peer this returns an arbitrary matching
 * object (lowest hc_id in walk order). Prefer ngx_hc_peer_any_down(). */
ngx_hc_peer_t  *ngx_hc_lookup_by_sockaddr(ngx_hc_shm_ctx_t *ctx,
                                          struct sockaddr *sa,
                                          socklen_t socklen);

/*
 * Plus-style aggregation: peer is down if ANY matching SHM object is down.
 * Lookup by upstream name + sockaddr across all hc_id.  *found (optional)
 * is set to the number of matching objects.  Returns 1 if any is down,
 * 0 if none are down (including the not-found case).
 */
ngx_uint_t      ngx_hc_peer_any_down(ngx_hc_shm_ctx_t *ctx, ngx_str_t *name,
                                     struct sockaddr *sa, socklen_t socklen,
                                     ngx_uint_t *found);

/* Same OR across every object with this sockaddr (name ignored). */
ngx_uint_t      ngx_hc_peer_any_down_by_sockaddr(ngx_hc_shm_ctx_t *ctx,
                                                 struct sockaddr *sa,
                                                 socklen_t socklen,
                                                 ngx_uint_t *found);

/*
 * Drop a reference obtained from ngx_hc_lookup() or ngx_hc_add_peer().
 * When refs reaches zero a subsequent reconcile may free the peer
 * (subject to ownership and generation rules).
 * Safe to call only while the shared zone still exists; after zone
 * destruction/unmapping this becomes a no-op (same contract as
 * ngx_hc_check_finished).
 */
void             ngx_hc_peer_release(ngx_hc_shm_ctx_t *ctx,
                                     ngx_hc_peer_t    *peer);

/*
 * Return the upstream name that was used as the hash key for this peer
 * (points into slab memory owned by the hash node).  Valid only while
 * the peer object itself is alive (i.e. while the caller holds a ref
 * or the peer is otherwise protected).  Returns NULL on invalid peer.
 */
ngx_str_t       *ngx_hc_peer_upstream_name(ngx_hc_peer_t *peer);

/*
 * Called when an async probe finishes (ok != 0 means success).
 * Must be called for every peer that was successfully claimed, even if
 * the probe failed to start.  This drops the strong reference taken by
 * the claim and clears ownership.
 *
 * Because the claim itself increments refs, the peer object cannot be
 * freed while any probe still holds it (while the zone still exists).
 * Therefore check_finished is safe for arbitrarily late calls as long
 * as the shared zone has not been destroyed.
 *
 * If the zone has already been destroyed/unmapped (reload that recreated
 * the zone, or process exit), this function becomes a no-op: it does not
 * touch the peer pointer at all.  Touching it would be a use-after-free.
 * Leaking the claim in this situation is harmless - the whole slab is
 * gone.
 */
void             ngx_hc_check_finished(ngx_hc_shm_ctx_t *ctx,
                                       ngx_slab_pool_t  *pool,
                                       ngx_hc_peer_t    *peer,
                                       ngx_int_t         ok,
                                       ngx_msec_t        rt);

/* last_rt sentinel: no completed probe yet / do not update last_rt */
#define NGX_HC_RT_NONE  ((ngx_msec_t) -1)

/*
 * NGX_HC_CHECK_TIMEOUT must be >= the longest possible probe
 * (connect + I/O + application timeout).  Probe implementations are
 * expected to enforce their own hard timeout and always call
 * ngx_hc_check_finished().
 *
 * NGX_HC_OWNER_TIMEOUT is the interval after which reconcile will
 * check whether the owning worker is still alive (via kill(pid, 0)).
 * - If the worker is dead (ESRCH), ownership is force-cleared and the
 *   strong reference is dropped.  This recovers peers after a crash.
 * - If the worker is still alive, the peer stays owned and pinned
 *   (refs > 0).  No free is possible -> zero use-after-free risk even
 *   for extremely long-running probes.
 *
 * Important safety properties (zero UAF while the zone lives):
 *   - a peer is never freed while refs > 0;
 *   - a successful claim always increments refs (probe holds a strong ref);
 *   - check_finished decrements that ref and clears ownership only when
 *     the caller is still the recorded owner (when the zone still exists);
 *   - dead workers are detected by kill(0) and their ref is dropped safely
 *     (they can never call check_finished);
 *   - live but hung probes simply keep the object alive until they finish
 *     or the worker is killed by the administrator / OOM / etc.
 *
 * Pure lookup refs (without ownership) are never force-cleared.
 * A dead pure-ref holder may therefore leak the peer object until the
 * shared zone is destroyed or recreated.  This is intentional: forcing
 * the ref count to zero while a live holder might still exist would
 * open a use-after-free window.  Callers are expected to keep pure
 * lookup refs short-lived; long-held pure refs from live processes are
 * considered misuse but will not cause UAF - only a temporary leak of
 * the peer structure.
 *
 * Zone-destruction safety:
 *   If the shared zone has already been destroyed/unmapped, both
 *   ngx_hc_check_finished and ngx_hc_peer_release become pure no-ops
 *   when given a NULL ctx (or a ctx whose internal pointers are NULL).
 *   Callers must not invoke these functions with a dangling ctx pointer
 *   that still points into unmapped memory; doing so is undefined
 *   behaviour.  In normal nginx lifecycle (old workers exit promptly
 *   after reload) this does not arise.  The leaked claim/ref is
 *   irrelevant once the whole slab is gone.
 *
 * Consequently there is no time window in which a late check_finished
 * can observe a freed peer while the zone is still mapped.  The only
 * cost is a possible temporary leak of peer objects belonging to
 * pathologically hung (but still living) workers or to dead pure-ref
 * holders; such cases are rare and the objects are reclaimed on the
 * next zone recreation.
 *
 * OWNER_TIMEOUT must be strictly larger than NGX_HC_CHECK_TIMEOUT.
 */
#define NGX_HC_CHECK_TIMEOUT  10000

#define NGX_HC_OWNER_TIMEOUT  (NGX_HC_CHECK_TIMEOUT + 2000)

#endif
