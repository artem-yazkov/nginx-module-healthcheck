#include "ngx_healthcheck_shm.h"


/* ------------------------------------------------------------------ */
/*  Internal structures                                               */
/* ------------------------------------------------------------------ */

typedef struct ngx_hc_hash_node_s  ngx_hc_hash_node_t;

struct ngx_hc_hash_node_s {
    ngx_hc_hash_node_t     *next;
    ngx_str_t               upstream;
    struct sockaddr_storage sockaddr;
    socklen_t               socklen;
    ngx_uint_t              hc_id;
    ngx_hc_peer_t          *peer;
};

typedef struct {
    ngx_uint_t              size;
    ngx_hc_hash_node_t    **buckets;
    ngx_shmtx_t             mutex;
    ngx_shmtx_sh_t          lock;
} ngx_hc_hash_t;

typedef struct {
    ngx_rbtree_node_t       node;
    ngx_hc_peer_t          *peer;
} ngx_hc_timer_node_t;

typedef struct {
    ngx_rbtree_t            rbtree;
    ngx_rbtree_node_t       sentinel;
    ngx_shmtx_t             mutex;
    ngx_shmtx_sh_t          lock;
} ngx_hc_timer_tree_t;

/*
 * Per-worker counters and identity, stored in SHM so any worker can
 * render a consistent report.  Indexed by ngx_worker (0 .. nworkers-1).
 * pid is published once from start_timers; checks/walks are atomic.
 */
typedef struct {
    ngx_atomic_t            checks;   /* successful try_own / started probes */
    ngx_atomic_t            walks;    /* reconcile walks performed */
    ngx_atomic_t            pid;      /* ngx_pid of the worker (0 = unset) */
} ngx_hc_worker_slot_t;

struct ngx_hc_shm_ctx_s {
    ngx_hc_hash_t          *hash;
    ngx_hc_timer_tree_t    *timers;
    ngx_atomic_t            peer_count;
    ngx_atomic_t            generation;
    ngx_atomic_t            last_reconcile;
    ngx_atomic_t            reconcile_in_progress;  /* 0/1: exclusive claim for reconcile */
    ngx_atomic_t            reconcile_start;        /* msec when current reconcile claimed */
    ngx_pid_t               reconcile_owner;        /* worker that currently holds the claim */

    ngx_hc_worker_slot_t   *workers;
    ngx_uint_t              nworkers;
};

typedef struct {
    ngx_str_t               upstream;
    struct sockaddr        *sockaddr;
    socklen_t               socklen;
    ngx_uint_t              hc_id;
} ngx_hc_key_t;

#define NGX_HC_RECONCILE_INTERVAL   15000
#define NGX_HC_CHECK_TICK           200
#define NGX_HC_CHECK_TICK_BUSY      50
#define NGX_HC_DUE_COUNT_LIMIT      512
#define NGX_HC_BATCH_MAX            128
#define NGX_HC_DEFAULT_INTERVAL     5000
#define NGX_HC_RECONCILE_MAX_NODES  4096   /* soft limit per reconcile pass */

/*
 * Max worker slots in SHM.  Allocated in init_zone without reading conf
 * (ngx_cycle->conf_ctx is not safe during zone init).  Actual worker
 * count is published later from start_timers when the cycle is live.
 */
#define NGX_HC_WORKERS_MAX          1024

/* ================================================================== */
/*  Key helpers                                                       */
/* ================================================================== */

/*
 * Compare two peer keys: sockaddr, then hc_id, then upstream name.
 */
static ngx_int_t
ngx_hc_key_cmp(const ngx_hc_key_t *a, const ngx_hc_key_t *b)
{
    ngx_int_t  rc;

    rc = ngx_cmp_sockaddr(a->sockaddr, a->socklen,
                          b->sockaddr, b->socklen, 1);
    if (rc != 0) {
        return rc;
    }

    if (a->hc_id != b->hc_id) {
        return (a->hc_id < b->hc_id) ? -1 : 1;
    }

    if (a->upstream.len != b->upstream.len) {
        return (a->upstream.len < b->upstream.len) ? -1 : 1;
    }

    return ngx_strncmp(a->upstream.data, b->upstream.data, a->upstream.len);
}

/*
 * CRC32 of upstream name + sockaddr + hc_id.
 */
static uint32_t
ngx_hc_key_hash(const ngx_hc_key_t *key)
{
    uint32_t   h;
    ngx_uint_t hc_id;

    h = ngx_crc32_short(key->upstream.data, key->upstream.len);
    ngx_crc32_update(&h, (u_char *) key->sockaddr, key->socklen);
    hc_id = key->hc_id;
    ngx_crc32_update(&h, (u_char *) &hc_id, sizeof(hc_id));
    return h;
}

/*
 * Round n up to the next power of two.
 */
static ngx_uint_t
ngx_hc_round_up_pow2(ngx_uint_t n)
{
    if (n <= 1) {
        return 1;
    }

    n--;
    n |= n >> 1;
    n |= n >> 2;
    n |= n >> 4;
    n |= n >> 8;
    n |= n >> 16;
#if (NGX_PTR_SIZE == 8)
    n |= n >> 32;
#endif
    return n + 1;
}

/* ================================================================== */
/*  Bucket count from zone size                                       */
/* ================================================================== */

/*
 * Estimate a power-of-two bucket count that fits into shm_size together
 * with headers and a reasonable per-peer footprint.
 */
static ngx_uint_t
ngx_hc_hash_calc_buckets(size_t shm_size)
{
    size_t      permanent = 64 * 1024, per_elem = 128;
    size_t      header, cost, available, max_elems, buckets_mem;
    ngx_uint_t  buckets;

    if (shm_size < 32 * 1024) {
        return 0;
    }

    header = sizeof(ngx_hc_shm_ctx_t) + sizeof(ngx_hc_hash_t)
           + sizeof(ngx_hc_timer_tree_t);
    cost = sizeof(ngx_hc_hash_node_t) + sizeof(ngx_hc_peer_t) + 32
         + sizeof(ngx_hc_timer_node_t) + per_elem;

    if (permanent + header >= shm_size) {
        return 0;
    }

    available = shm_size - permanent - header;
    max_elems = available / cost;
    if (max_elems < 32) {
        return 0;
    }

    buckets = ngx_hc_round_up_pow2((ngx_uint_t) (max_elems * 100 / 65));
    if (buckets < 64) {
        buckets = 64;
    }

    for ( ;; ) {
        buckets_mem = buckets * sizeof(ngx_hc_hash_node_t *);
        if (header + buckets_mem + permanent < shm_size) {
            break;
        }
        if (buckets <= 64) {
            return 0;
        }
        buckets >>= 1;
    }

    return buckets;
}

/* ================================================================== */
/*  Hash table                                                        */
/* ================================================================== */

/*
 * Allocate hash table and its mutex inside the slab pool.
 */
static ngx_hc_hash_t *
ngx_hc_hash_init(ngx_slab_pool_t *pool, ngx_uint_t buckets)
{
    ngx_hc_hash_t  *h;
    u_char         *file = NULL;

    h = ngx_slab_calloc(pool, sizeof(ngx_hc_hash_t));
    if (h == NULL) {
        ngx_log_error(NGX_LOG_ERR, ngx_cycle->log, 0,
                      "hc: slab alloc failed for hash table");
        return NULL;
    }

    h->size = buckets;
    h->buckets = ngx_slab_calloc(pool, buckets * sizeof(ngx_hc_hash_node_t *));
    if (h->buckets == NULL) {
        ngx_log_error(NGX_LOG_ERR, ngx_cycle->log, 0,
                      "hc: slab alloc failed for hash buckets (n=%ui)", buckets);
        ngx_slab_free(pool, h);
        return NULL;
    }

#if !(NGX_HAVE_ATOMIC_OPS)
    file = ngx_slab_alloc(pool, 16);
    if (file) {
        ngx_sprintf(file, "hc_hash%Z");
    }
#endif

    if (ngx_shmtx_create(&h->mutex, &h->lock, file) != NGX_OK) {
        if (file) {
            ngx_slab_free(pool, file);
        }
        ngx_slab_free(pool, h->buckets);
        ngx_slab_free(pool, h);
        return NULL;
    }

    return h;
}

/*
 * Free one hash node and decrement peer_count.
 */
static void
ngx_hc_hash_node_free(ngx_slab_pool_t *pool, ngx_hc_hash_node_t *node,
                      ngx_atomic_t *peer_count)
{
    ngx_uint_t  had_peer = (node->peer != NULL);

    if (node->peer) {
        ngx_slab_free(pool, node->peer);
    }
    if (node->upstream.data) {
        ngx_slab_free(pool, node->upstream.data);
    }
    ngx_slab_free(pool, node);

    /* only peers that were successfully inserted incremented the counter */
    if (peer_count && had_peer) {
        (void) ngx_atomic_fetch_add(peer_count, -1);
    }
}

/*
 * Insert peer uniquely. Caller must hold hash mutex.
 * Returns existing or newly allocated value.
 */
static ngx_hc_peer_t *
ngx_hc_hash_insert(ngx_hc_hash_t *h, ngx_slab_pool_t *pool,
                   ngx_str_t *upstream, struct sockaddr *sa, socklen_t socklen,
                   ngx_uint_t hc_id, ngx_atomic_t *peer_count)
{
    uint32_t             idx;
    ngx_hc_hash_node_t  *node, *p;
    ngx_hc_key_t         key, tkey;
    ngx_hc_peer_t       *value;

    key.upstream = *upstream;
    key.sockaddr = sa;
    key.socklen = socklen;
    key.hc_id = hc_id;
    idx = ngx_hc_key_hash(&key) & (h->size - 1);

    for (p = h->buckets[idx]; p; p = p->next) {
        tkey.upstream = p->upstream;
        tkey.sockaddr = (struct sockaddr *) &p->sockaddr;
        tkey.socklen = p->socklen;
        tkey.hc_id = p->hc_id;
        if (ngx_hc_key_cmp(&key, &tkey) == 0) {
            return p->peer;
        }
    }

    node = ngx_slab_calloc(pool, sizeof(ngx_hc_hash_node_t));
    if (node == NULL) {
        ngx_log_error(NGX_LOG_ERR, ngx_cycle->log, 0,
                      "hc: slab alloc failed for hash node (upstream=\"%V\")",
                      upstream);
        return NULL;
    }

    node->upstream.data = ngx_slab_alloc(pool, upstream->len);
    if (node->upstream.data == NULL) {
        ngx_log_error(NGX_LOG_ERR, ngx_cycle->log, 0,
                      "hc: slab alloc failed for upstream name (len=%uz, upstream=\"%V\")",
                      upstream->len, upstream);
        ngx_slab_free(pool, node);
        return NULL;
    }
    ngx_memcpy(node->upstream.data, upstream->data, upstream->len);
    node->upstream.len = upstream->len;

    if (socklen > sizeof(struct sockaddr_storage)) {
        ngx_slab_free(pool, node->upstream.data);
        ngx_slab_free(pool, node);
        return NULL;
    }
    ngx_memcpy(&node->sockaddr, sa, socklen);
    node->socklen = socklen;
    node->hc_id = hc_id;

    value = ngx_slab_calloc(pool, sizeof(ngx_hc_peer_t));
    if (value == NULL) {
        ngx_log_error(NGX_LOG_ERR, ngx_cycle->log, 0,
                      "hc: slab alloc failed for peer object (upstream=\"%V\")",
                      upstream);
        ngx_slab_free(pool, node->upstream.data);
        ngx_slab_free(pool, node);
        return NULL;
    }
    ngx_memcpy(&value->sockaddr, sa, socklen);
    value->socklen = socklen;
    value->hc_id = hc_id;
    value->owner = NGX_INVALID_PID;
    value->refs = 0;          /* ngx_atomic_t */
    value->hash_node = node;
    value->upstream = NULL;   /* never store process-local pointers in shm */
    value->create_time = ngx_current_msec;
    value->stale_detected = 0;

    node->peer = value;
    node->next = h->buckets[idx];
    h->buckets[idx] = node;

    if (peer_count) {
        (void) ngx_atomic_fetch_add(peer_count, 1);
    }

    return value;
}

/*
 * Find value by upstream name + sockaddr.
 * Takes hash mutex for the duration of the lookup and increments refs
 * (atomic).  Caller must pair every successful lookup with
 * ngx_hc_peer_release().
 */
ngx_hc_peer_t *
ngx_hc_lookup(ngx_hc_shm_ctx_t *ctx, ngx_str_t *name,
              struct sockaddr *sa, socklen_t socklen)
{
    uint32_t             idx;
    ngx_hc_hash_node_t  *p;
    ngx_hc_key_t         key, tkey;
    ngx_hc_hash_t       *h;
    ngx_hc_peer_t       *value = NULL;

    if (ctx == NULL || ctx->hash == NULL) {
        return NULL;
    }

    h = ctx->hash;

    key.upstream = *name;
    key.sockaddr = sa;
    key.socklen = socklen;
    key.hc_id = 0;
    idx = ngx_hc_key_hash(&key) & (h->size - 1);

    ngx_shmtx_lock(&h->mutex);

    for (p = h->buckets[idx]; p; p = p->next) {
        tkey.upstream = p->upstream;
        tkey.sockaddr = (struct sockaddr *) &p->sockaddr;
        tkey.socklen = p->socklen;
        tkey.hc_id = p->hc_id;
        if (ngx_hc_key_cmp(&key, &tkey) == 0) {
            value = p->peer;
            if (value) {
                (void) ngx_atomic_fetch_add(&value->refs, 1);
            }
            break;
        }
    }

    ngx_shmtx_unlock(&h->mutex);

    return value;
}


/* Fallback: find peer by sockaddr only (full hash walk, rare path). */
ngx_hc_peer_t *
ngx_hc_lookup_by_sockaddr(ngx_hc_shm_ctx_t *ctx,
                          struct sockaddr *sa, socklen_t socklen)
{
    ngx_uint_t           b;
    ngx_hc_hash_node_t  *p;
    ngx_hc_hash_t       *h;
    ngx_hc_peer_t       *value = NULL;

    if (ctx == NULL || ctx->hash == NULL || sa == NULL || socklen == 0) {
        return NULL;
    }

    h = ctx->hash;

    ngx_shmtx_lock(&h->mutex);

    for (b = 0; b < h->size && value == NULL; b++) {
        for (p = h->buckets[b]; p; p = p->next) {
            if (p->socklen == socklen
                && ngx_cmp_sockaddr(sa, socklen,
                                    (struct sockaddr *) &p->sockaddr,
                                    p->socklen, 1) == 0)
            {
                value = p->peer;
                if (value) {
                    (void) ngx_atomic_fetch_add(&value->refs, 1);
                }
                break;
            }
        }
    }

    ngx_shmtx_unlock(&h->mutex);

    return value;
}


ngx_uint_t
ngx_hc_peer_any_down(ngx_hc_shm_ctx_t *ctx, ngx_str_t *name,
                     struct sockaddr *sa, socklen_t socklen,
                     ngx_uint_t *found)
{
    ngx_uint_t           b, n = 0, down = 0;
    ngx_hc_hash_node_t  *p;
    ngx_hc_hash_t       *h;

    if (found) {
        *found = 0;
    }

    if (ctx == NULL || ctx->hash == NULL || sa == NULL || socklen == 0) {
        return 0;
    }

    h = ctx->hash;

    ngx_shmtx_lock(&h->mutex);

    for (b = 0; b < h->size; b++) {
        for (p = h->buckets[b]; p; p = p->next) {
            if (p->socklen != socklen
                || ngx_cmp_sockaddr(sa, socklen,
                                    (struct sockaddr *) &p->sockaddr,
                                    p->socklen, 1) != 0)
            {
                continue;
            }

            if (name && name->data && name->len) {
                if (p->upstream.len != name->len
                    || ngx_strncmp(p->upstream.data, name->data, name->len) != 0)
                {
                    continue;
                }
            }

            n++;
            if (p->peer && p->peer->down) {
                down = 1;
            }
        }
    }

    ngx_shmtx_unlock(&h->mutex);

    if (found) {
        *found = n;
    }

    return down;
}


ngx_uint_t
ngx_hc_peer_any_down_by_sockaddr(ngx_hc_shm_ctx_t *ctx,
                                 struct sockaddr *sa, socklen_t socklen,
                                 ngx_uint_t *found)
{
    return ngx_hc_peer_any_down(ctx, NULL, sa, socklen, found);
}


/*
 * Drop one reference obtained from ngx_hc_lookup() or ngx_hc_add_peer().
 * Uses atomic decrement under the hash mutex so that a concurrent free
 * decision in reconcile observes a consistent state.
 * When refs reaches zero a subsequent reconcile may free the peer
 * (subject to ownership and generation rules).
 *
 * Zone-destruction safety: if the shared zone has already been
 * destroyed/unmapped the peer/ctx pointers may be invalid.  The early
 * null checks only protect against a NULL ctx or a partially-cleared
 * ctx; they cannot protect against a dangling (unmapped) ctx pointer.
 * Callers must not invoke this after the zone is gone (same contract
 * as ngx_hc_check_finished).  In normal nginx lifecycle this does not
 * arise because old workers exit before the old shm is fully reclaimed.
 */
void
ngx_hc_peer_release(ngx_hc_shm_ctx_t *ctx, ngx_hc_peer_t *peer)
{
    if (ctx == NULL || peer == NULL || ctx->hash == NULL) {
        return;
    }

    ngx_shmtx_lock(&ctx->hash->mutex);

    /* Never drive refs below zero even under concurrent misuse. */
    if (peer->refs > 0) {
        (void) ngx_atomic_fetch_add(&peer->refs, -1);
    }

    ngx_shmtx_unlock(&ctx->hash->mutex);
}


/*
 * Return pointer to the upstream name stored in the hash node that owns
 * this peer.  The string lives in the slab and remains valid as long as
 * the peer object itself is not freed.
 */
ngx_str_t *
ngx_hc_peer_upstream_name(ngx_hc_peer_t *peer)
{
    ngx_hc_hash_node_t  *node;

    if (peer == NULL || peer->hash_node == NULL) {
        return NULL;
    }

    node = (ngx_hc_hash_node_t *) peer->hash_node;
    return &node->upstream;
}

/* ================================================================== */
/*  Timer tree                                                        */
/* ================================================================== */

/*
 * Create empty rbtree ordered by next_check.
 */
static ngx_hc_timer_tree_t *
ngx_hc_timer_tree_init(ngx_slab_pool_t *pool)
{
    ngx_hc_timer_tree_t  *t;
    u_char               *file = NULL;

    t = ngx_slab_calloc(pool, sizeof(ngx_hc_timer_tree_t));
    if (t == NULL) {
        ngx_log_error(NGX_LOG_ERR, ngx_cycle->log, 0,
                      "hc: slab alloc failed for timer tree");
        return NULL;
    }

    ngx_rbtree_init(&t->rbtree, &t->sentinel, ngx_rbtree_insert_timer_value);

#if !(NGX_HAVE_ATOMIC_OPS)
    file = ngx_slab_alloc(pool, 16);
    if (file) {
        ngx_sprintf(file, "hc_tm%Z");
    }
#endif

    if (ngx_shmtx_create(&t->mutex, &t->lock, file) != NGX_OK) {
        if (file) {
            ngx_slab_free(pool, file);
        }
        ngx_slab_free(pool, t);
        return NULL;
    }

    return t;
}

/*
 * Remove value from the timer tree if present (mutex must be held).
 */
static void
ngx_hc_timer_delete_locked(ngx_hc_timer_tree_t *t, ngx_slab_pool_t *pool,
                           ngx_hc_peer_t *value)
{
    ngx_hc_timer_node_t  *tn;

    if (value->timer_node == NULL) {
        return;
    }

    tn = (ngx_hc_timer_node_t *) value->timer_node;
    ngx_rbtree_delete(&t->rbtree, &tn->node);
    ngx_slab_free(pool, tn);
    value->timer_node = NULL;
}

/*
 * (Re)insert value into the timer tree keyed by next_check.
 * Mutex must be held. On allocation failure the peer is left
 * without a timer node (will be recovered on next reconcile).
 */
static ngx_int_t
ngx_hc_timer_add_locked(ngx_hc_timer_tree_t *t, ngx_slab_pool_t *pool,
                        ngx_hc_peer_t *value)
{
    ngx_hc_timer_node_t  *tn;

    ngx_hc_timer_delete_locked(t, pool, value);

    tn = ngx_slab_alloc(pool, sizeof(ngx_hc_timer_node_t));
    if (tn == NULL) {
        /* No timer_node; next reconcile/mark will retry the insert. */
        ngx_log_error(NGX_LOG_ERR, ngx_cycle->log, 0,
                      "hc: slab alloc failed for timer node "
                      "(will retry on next reconcile)");
        return NGX_ERROR;
    }

    tn->node.key = value->next_check;
    tn->peer = value;
    value->timer_node = &tn->node;
    ngx_rbtree_insert(&t->rbtree, &tn->node);
    return NGX_OK;
}

/*
 * Return the earliest due peer (next_check <= now), or NULL.
 * Does not remove the node.
 */
static ngx_hc_peer_t *
ngx_hc_timer_get_due_locked(ngx_hc_timer_tree_t *t, ngx_msec_t now)
{
    ngx_rbtree_node_t   *node, *sentinel;
    ngx_hc_timer_node_t *tn;

    node = t->rbtree.root;
    sentinel = t->rbtree.sentinel;
    if (node == sentinel) {
        return NULL;
    }

    while (node->left != sentinel) {
        node = node->left;
    }

    tn = (ngx_hc_timer_node_t *) node;
    if ((ngx_msec_t) tn->node.key > now) {
        return NULL;
    }

    return tn->peer;
}

/*
 * Peek leftmost key without counting. Returns 1 if any node is due.
 */
static ngx_int_t
ngx_hc_timer_has_due_locked(ngx_hc_timer_tree_t *t, ngx_msec_t now)
{
    return ngx_hc_timer_get_due_locked(t, now) != NULL;
}

/*
 * Count overdue peers up to 'limit' (for dynamic batch sizing).
 */
static ngx_uint_t
ngx_hc_timer_count_due_locked(ngx_hc_timer_tree_t *t, ngx_msec_t now,
                              ngx_uint_t limit)
{
    ngx_rbtree_node_t   *node, *sentinel;
    ngx_hc_timer_node_t *tn;
    ngx_uint_t           count = 0;

    sentinel = t->rbtree.sentinel;
    if (t->rbtree.root == sentinel) {
        return 0;
    }

    for (node = ngx_rbtree_min(t->rbtree.root, sentinel);
         node && count < limit;
         node = ngx_rbtree_next(&t->rbtree, node))
    {
        tn = (ngx_hc_timer_node_t *) node;

        if ((ngx_msec_t) tn->node.key > now) {
            break;
        }
        count++;
    }

    return count;
}

/*
 * Share overdue work among workers: due/workers + small base, clamped.
 */
static ngx_uint_t
ngx_hc_dynamic_limit(ngx_uint_t due)
{
    ngx_core_conf_t *cc = (ngx_core_conf_t *) ngx_get_conf(ngx_cycle->conf_ctx,
                                                           ngx_core_module);
    ngx_uint_t w, limit;

    w = (cc->worker_processes > 0) ? (ngx_uint_t) cc->worker_processes : 1;
    limit = due / w + 8;

    if (limit < 8) {
        limit = 8;
    }
    if (limit > NGX_HC_BATCH_MAX) {
        limit = NGX_HC_BATCH_MAX;
    }
    return limit;
}

/*
 * Try to claim ownership of a peer for probing.
 * Ownership is exclusive and is never stolen by time alone.
 * A live (even extremely slow) probe keeps the peer until it calls
 * check_finished or the worker dies.  Recovery of a dead worker is
 * performed only in reconcile via kill(pid, 0).
 *
 * On success the function also takes a strong reference (refs++).
 * The matching ngx_hc_check_finished() must drop it.
 * Caller must hold the timers mutex.
 */
static ngx_int_t
ngx_hc_try_own(ngx_hc_peer_t *value, ngx_msec_t now)
{
    if (value->owner != NGX_INVALID_PID) {
        return 0;
    }

    value->owner = ngx_pid;
    value->owner_time = now;
    (void) ngx_atomic_fetch_add(&value->refs, 1);   /* strong ref for the probe */
    return 1;
}

/* ================================================================== */
/*  Reconcile                                                         */
/* ================================================================== */

typedef struct {
    ngx_hc_shm_ctx_t  *ctx;
    ngx_slab_pool_t   *pool;
    ngx_uint_t         gen;
} ngx_hc_mark_ctx_t;

static ngx_msec_t ngx_hc_peer_next_delay(ngx_hc_peer_t *value);
static ngx_msec_t ngx_hc_peer_apply_config(ngx_hc_peer_t *value,
                                           ngx_hc_peer_ref_t *peer_ref);

/*
 * Callback from module walk.
 * Takes short-lived locks only around the critical section.
 */
static void
ngx_hc_mark_peer_cb(ngx_hc_peer_ref_t *peer_ref, void *data)
{
    ngx_hc_mark_ctx_t  *mc = data;
    ngx_hc_peer_t      *value;
    ngx_msec_t          now, interval, old_interval;

    if (peer_ref->name == NULL || peer_ref->sockaddr == NULL) {
        return;
    }

    ngx_shmtx_lock(&mc->ctx->hash->mutex);
    ngx_shmtx_lock(&mc->ctx->timers->mutex);

    value = ngx_hc_hash_insert(mc->ctx->hash, mc->pool,
                               peer_ref->name, peer_ref->sockaddr,
                               peer_ref->socklen, peer_ref->hc_id,
                               &mc->ctx->peer_count);
    if (value == NULL) {
        ngx_shmtx_unlock(&mc->ctx->timers->mutex);
        ngx_shmtx_unlock(&mc->ctx->hash->mutex);
        return;
    }

    value->generation = mc->gen;
    value->stale_detected = 0;  /* no longer stale */
    /* deliberately NOT storing peer_ref->upstream - process-local pointer
     * would dangle after reload. See comment on ngx_hc_peer_t.upstream. */

    old_interval = value->interval;
    interval = ngx_hc_peer_apply_config(value, peer_ref);

    /*
     * If interval changed and the peer is idle (has a timer, not owned),
     * reschedule immediately so a config change takes effect promptly.
     * Owned peers keep their current schedule; the new interval/jitter
     * are applied in check_finished.
     */
    if (old_interval != interval
        && value->timer_node != NULL
        && value->owner == NGX_INVALID_PID)
    {
        now = ngx_current_msec;
        value->next_check = now + ngx_hc_peer_next_delay(value);
        (void) ngx_hc_timer_add_locked(mc->ctx->timers, mc->pool, value);
    }

    /* schedule only if the peer is not already in the timer tree
       and is not currently owned by a live check */
    if (value->timer_node == NULL && value->owner == NGX_INVALID_PID) {
        now = ngx_current_msec;
        /* initial spread across the full interval */
        value->next_check = now + (ngx_msec_t) (ngx_random() % (interval + 1));
        (void) ngx_hc_timer_add_locked(mc->ctx->timers, mc->pool, value);
    }

    ngx_shmtx_unlock(&mc->ctx->timers->mutex);
    ngx_shmtx_unlock(&mc->ctx->hash->mutex);
}

/*
 * Full sync with upstream peer lists + recovery of stuck in-flight peers.
 *
 * Generation is bumped under a short lock, the external walk runs without
 * holding hc mutexes, then the sweep + stuck recovery runs under both locks.
 */
static void
ngx_hc_reconcile(ngx_hc_shm_ctx_t *ctx, ngx_slab_pool_t *pool,
                 ngx_hc_peer_walk_pt walk, void *walk_ctx)
{
    ngx_uint_t            b, gen;
    ngx_hc_hash_node_t  **pp, *node;
    ngx_hc_peer_t        *value;
    ngx_hc_mark_ctx_t     mc;
    ngx_msec_t            now;

    if (ctx == NULL || walk == NULL) {
        /* defensive: make sure we never leave the claim flag stuck */
        if (ctx) {
            ngx_shmtx_lock(&ctx->hash->mutex);
            ctx->reconcile_in_progress = 0;
            ctx->reconcile_start = 0;
            ctx->reconcile_owner = NGX_INVALID_PID;
            ngx_shmtx_unlock(&ctx->hash->mutex);
        }
        return;
    }

    now = ngx_current_msec;

    /* 1. Quickly claim a new generation */
    ngx_shmtx_lock(&ctx->hash->mutex);
    gen = (ngx_uint_t) ngx_atomic_fetch_add(&ctx->generation, 1) + 1;
    if (gen == 0) {
        gen = 1;
        ctx->generation = 1;
    }
    ngx_shmtx_unlock(&ctx->hash->mutex);

    /* 2. Walk without holding hc locks.
       The callback takes short locks per peer. */
    mc.ctx  = ctx;
    mc.pool = pool;
    mc.gen  = gen;
    walk(walk_ctx, ngx_hc_mark_peer_cb, &mc);

    /* 3. Sweep stale peers and recover stuck (dead) owners.
     *
     * Zero-UAF model:
     *   - A successful claim takes a strong ref (refs++).
     *   - check_finished drops that ref and clears ownership only when
     *     the caller is still the recorded owner.
     *   - We never free while refs > 0 (strict invariant; pure refs are
     *     never force-cleared).
     *   - For an owner that has exceeded OWNER_TIMEOUT we only force-clear
     *     when kill(pid, 0) proves the worker is dead (ESRCH).  A live
     *     but hung worker keeps the peer pinned; no UAF is possible.
     *   - Once owner is INVALID and refs == 0 the peer may be freed
     *     immediately (no extra grace window is required beyond the
     *     create_time race protection).
     *   - Pure-ref leaks from dead holders are accepted until zone
     *     recreation; this is safer than risking UAF.
     */
    ngx_shmtx_lock(&ctx->hash->mutex);
    ngx_shmtx_lock(&ctx->timers->mutex);

    {
        ngx_uint_t  processed = 0;
        ngx_int_t   truncated = 0;

        for (b = 0; b < ctx->hash->size && !truncated; b++) {
            pp = &ctx->hash->buckets[b];

            while (*pp) {
                node  = *pp;
                value = node->peer;

                if (value == NULL || value->generation != gen) {
                    /* ---------- stale peer ---------- */

                    /*
                     * First try to recover a dead owner so that the peer
                     * becomes freeable in this same pass (no extra 15 s delay).
                     */
                    if (value
                        && value->owner != NGX_INVALID_PID
                        && (now - value->owner_time) > NGX_HC_OWNER_TIMEOUT)
                    {
                        if (kill(value->owner, 0) == -1 && errno == ESRCH) {
                            ngx_log_error(NGX_LOG_WARN, ngx_cycle->log, 0,
                                          "hc: force-clear dead owner %P "
                                          "for stale peer", value->owner);
                            value->owner = NGX_INVALID_PID;
                            value->owner_time = now;
                            if (value->refs > 0) {
                                (void) ngx_atomic_fetch_add(&value->refs, -1);
                            }
                        }
                        /* else: live hung probe -> leave pinned */
                    }

                    /*
                     * Record first observation of pure refs on a stale peer
                     * (informational / future use).  Pure refs are deliberately
                     * never force-cleared: doing so would open a UAF window
                     * against a live holder that kept the pure ref longer
                     * than expected.  Dead pure-ref holders may therefore
                     * leak the peer until the zone is recreated; this is
                     * preferred over risking use-after-free.
                     */
                    if (value
                        && value->owner == NGX_INVALID_PID
                        && value->refs > 0
                        && value->stale_detected == 0)
                    {
                        value->stale_detected = now;
                    }

                    /* still not freeable?
                     * Also protect peers that were created very recently
                     * (grace window).  This closes the race where a peer
                     * is added via ngx_hc_add_peer concurrently with a
                     * reconcile whose walk() snapshot did not yet contain it:
                     * such a peer would otherwise be treated as stale and
                     * freed even though it carries the correct generation
                     * or is about to be re-marked. */
                    if (value
                        && (value->owner != NGX_INVALID_PID
                            || value->refs > 0
                            || (now - value->create_time)
                               < NGX_HC_RECONCILE_INTERVAL))
                    {
                        pp = &node->next;
                        continue;
                    }

                    /* owner cleared (or never owned), refs == 0 and
                     * past the creation grace -> free now */
                    if (value) {
                        ngx_hc_timer_delete_locked(ctx->timers, pool, value);
                    }
                    *pp = node->next;
                    ngx_hc_hash_node_free(pool, node, &ctx->peer_count);
                    if (++processed >= NGX_HC_RECONCILE_MAX_NODES) {
                        truncated = 1;
                        break;
                    }
                    continue;
                }

                /* ---------- current generation: stuck recovery ---------- */
                if (value->timer_node == NULL
                    && value->owner != NGX_INVALID_PID
                    && (now - value->owner_time) > NGX_HC_OWNER_TIMEOUT)
                {
                    if (kill(value->owner, 0) == -1 && errno == ESRCH) {
                        ngx_log_error(NGX_LOG_WARN, ngx_cycle->log, 0,
                                      "hc: recover dead owner %P (stuck peer)",
                                      value->owner);
                        value->owner = NGX_INVALID_PID;
                        value->owner_time = now;
                        if (value->refs > 0) {
                            (void) ngx_atomic_fetch_add(&value->refs, -1);
                        }
                        value->next_check = now;
                        (void) ngx_hc_timer_add_locked(ctx->timers, pool, value);
                        if (++processed >= NGX_HC_RECONCILE_MAX_NODES) {
                            truncated = 1;
                            break;
                        }
                    }
                    /* else: live hung probe -> leave owned, will stay pinned */
                }

                pp = &node->next;
            }
        }

        /*
         * Always release the claim.  On a truncated pass we deliberately
         * leave last_reconcile unchanged so the next timer tick (or another
         * worker) will re-enter soon, re-walk and finish cleaning the
         * remaining old-generation peers.  Re-walk is cheap relative to
         * holding the mutexes for a huge hash.
         */
        ctx->reconcile_in_progress = 0;
        ctx->reconcile_start = 0;
        ctx->reconcile_owner = NGX_INVALID_PID;
        if (!truncated) {
            ctx->last_reconcile = now;
        }
    }

    ngx_shmtx_unlock(&ctx->timers->mutex);
    ngx_shmtx_unlock(&ctx->hash->mutex);

    ngx_log_error(NGX_LOG_INFO, ngx_cycle->log, 0,
                  "hc reconcile: peers=%uA gen=%ui",
                  ctx->peer_count, gen);
}

/* ================================================================== */
/*  Public add_peer                                                   */
/* ================================================================== */

/*
 * Explicit peer registration (resolve / add_peer hooks).
 * On success takes a strong ref (refs++); caller must call
 * ngx_hc_peer_release() - same contract as ngx_hc_lookup().
 */
ngx_hc_peer_t *
ngx_hc_add_peer(ngx_hc_shm_ctx_t *ctx, ngx_slab_pool_t *pool,
                ngx_hc_peer_ref_t *peer_ref)
{
    ngx_hc_peer_t  *value;
    ngx_msec_t      now, interval, old_interval;

    if (ctx == NULL || peer_ref == NULL || peer_ref->name == NULL
        || peer_ref->sockaddr == NULL)
    {
        return NULL;
    }

    ngx_shmtx_lock(&ctx->hash->mutex);
    ngx_shmtx_lock(&ctx->timers->mutex);

    value = ngx_hc_hash_insert(ctx->hash, pool, peer_ref->name,
                               peer_ref->sockaddr, peer_ref->socklen,
                               peer_ref->hc_id, &ctx->peer_count);

    if (value) {
        /* deliberately NOT storing peer_ref->upstream (dangling after reload) */
        /* Mark as current generation so a concurrent/soon reconcile
         * does not treat a freshly added peer as stale and free it. */
        value->generation = (ngx_uint_t) ctx->generation;
        value->stale_detected = 0;

        old_interval = value->interval;
        interval = ngx_hc_peer_apply_config(value, peer_ref);

        /*
         * Same interval-update logic as mark_peer_cb: reschedule an
         * idle peer immediately when the configured interval changes.
         */
        if (old_interval != interval
            && value->timer_node != NULL
            && value->owner == NGX_INVALID_PID)
        {
            now = ngx_current_msec;
            value->next_check = now + ngx_hc_peer_next_delay(value);
            (void) ngx_hc_timer_add_locked(ctx->timers, pool, value);
        }

        if (value->timer_node == NULL && value->owner == NGX_INVALID_PID) {
            now = ngx_current_msec;
            value->next_check = now + (ngx_msec_t) (ngx_random() % (interval + 1));
            (void) ngx_hc_timer_add_locked(ctx->timers, pool, value);
        }

        /* take a strong ref so the returned pointer is protected the same
         * way as ngx_hc_lookup(); caller must pair with ngx_hc_peer_release() */
        (void) ngx_atomic_fetch_add(&value->refs, 1);
    }

    ngx_shmtx_unlock(&ctx->timers->mutex);
    ngx_shmtx_unlock(&ctx->hash->mutex);

    return value;
}

/* ================================================================== */
/*  Timers                                                            */
/* ================================================================== */

/*
 * Periodic check scheduler: batch-pull due peers, release lock, probe.
 */
static void
ngx_hc_check_timer_handler(ngx_event_t *ev)
{
    ngx_hc_run_t       *run = ev->data;
    ngx_hc_shm_ctx_t   *ctx;
    ngx_slab_pool_t    *pool;
    ngx_hc_peer_t      *value, *batch[NGX_HC_BATCH_MAX];
    ngx_msec_t          now, delay = NGX_HC_CHECK_TICK;
    ngx_uint_t          due, limit, n = 0, i;

    if (run->zone == NULL || run->on_healthcheck == NULL) {
        /* no probe callback -> never claim, otherwise ownership/ref leak */
        goto rearm;
    }

    ctx = run->zone->data;
    pool = (ngx_slab_pool_t *) run->zone->shm.addr;
    if (ctx == NULL || ctx->timers == NULL) {
        goto rearm;
    }

    now = ngx_current_msec;
    ngx_shmtx_lock(&ctx->timers->mutex);

    /* fast path: empty tree or nothing due yet */
    if (!ngx_hc_timer_has_due_locked(ctx->timers, now)) {
        ngx_shmtx_unlock(&ctx->timers->mutex);
        goto rearm;
    }

    due = ngx_hc_timer_count_due_locked(ctx->timers, now, NGX_HC_DUE_COUNT_LIMIT);
    if (due >= NGX_HC_DUE_COUNT_LIMIT) {
        delay = NGX_HC_CHECK_TICK_BUSY;
    }

    limit = ngx_hc_dynamic_limit(due);

    /*
     * Walk due peers in order. Claim and remove only those we can own;
     * skip busy ones so a single owned peer does not block the rest of
     * the batch. Safe because we advance to ngx_rbtree_next before delete.
     */
    {
        ngx_rbtree_node_t   *node, *sentinel, *next;
        ngx_hc_timer_node_t *tn;

        sentinel = ctx->timers->rbtree.sentinel;
        node = ngx_rbtree_min(ctx->timers->rbtree.root, sentinel);

        while (node && n < limit) {
            tn = (ngx_hc_timer_node_t *) node;
            next = ngx_rbtree_next(&ctx->timers->rbtree, node);

            if ((ngx_msec_t) tn->node.key > now) {
                break;
            }

            value = tn->peer;

            if (ngx_hc_try_own(value, now)) {
                ngx_hc_timer_delete_locked(ctx->timers, pool, value);
                batch[n++] = value;
            }
            /* else: leave the node for its owner or a later tick */

            node = next;
        }
    }

    ngx_shmtx_unlock(&ctx->timers->mutex);

    if (n > 0 && ctx->workers && ngx_worker < ctx->nworkers) {
        (void) ngx_atomic_fetch_add(&ctx->workers[ngx_worker].checks, n);
    }

    for (i = 0; i < n; i++) {
        if (run->on_healthcheck) {
            run->on_healthcheck(ctx, pool, batch[i]);
        }
    }

rearm:
    ngx_add_timer(ev, delay);
}

/*
 * Reconcile timer: skip if another worker finished recently or a
 * reconcile is already in progress; otherwise claim the flag and run.
 * Rearm with per-worker jitter.
 */
static void
ngx_hc_reconcile_timer_handler(ngx_event_t *ev)
{
    ngx_hc_run_t      *run = ev->data;
    ngx_hc_shm_ctx_t  *ctx;
    ngx_slab_pool_t   *pool;
    ngx_msec_t         now, last, delay;

    if (run->zone == NULL || run->on_walk == NULL) {
        goto rearm;
    }

    ctx = run->zone->data;
    pool = (ngx_slab_pool_t *) run->zone->shm.addr;
    if (ctx == NULL || pool == NULL) {
        goto rearm;
    }

    now = ngx_current_msec;

    /* cheap check without lock: interval not elapsed */
    last = (ngx_msec_t) ctx->last_reconcile;
    if (last != 0 && (now - last) < NGX_HC_RECONCILE_INTERVAL) {
        goto rearm;
    }

    /* try to claim exclusive right to run reconcile */
    ngx_shmtx_lock(&ctx->hash->mutex);

    last = (ngx_msec_t) ctx->last_reconcile;
    if (last != 0 && (now - last) < NGX_HC_RECONCILE_INTERVAL) {
        ngx_shmtx_unlock(&ctx->hash->mutex);
        goto rearm;
    }

    /*
     * If the flag is set we only steal when the previous claim is
     * clearly dead or pathologically long.  Prefer kill(owner, 0)
     * so that a live (even slow) reconcile is not interrupted by
     * another worker.  The time bound (4x interval) is only a
     * safety net for the case where the owning worker is still
     * alive but completely stuck.
     */
    if (ctx->reconcile_in_progress) {
        ngx_msec_t  start = (ngx_msec_t) ctx->reconcile_start;
        ngx_pid_t   owner = ctx->reconcile_owner;
        ngx_int_t   alive = 0;

        if (owner != NGX_INVALID_PID
            && owner != ngx_pid
            && !(kill(owner, 0) == -1 && errno == ESRCH))
        {
            alive = 1;
        }

        if (alive
            && start != 0
            && (now - start) < (NGX_HC_RECONCILE_INTERVAL * 4))
        {
            ngx_shmtx_unlock(&ctx->hash->mutex);
            goto rearm;
        }
        /* owner is dead, or claim is extremely old -> steal */
    }

    ctx->reconcile_in_progress = 1;
    ctx->reconcile_start = now;
    ctx->reconcile_owner = ngx_pid;
    ngx_shmtx_unlock(&ctx->hash->mutex);

    if (ctx->workers && ngx_worker < ctx->nworkers) {
        (void) ngx_atomic_fetch_add(&ctx->workers[ngx_worker].walks, 1);
    }

    ngx_hc_reconcile(ctx, pool, run->on_walk, run->walk_ctx);

rearm:
    /* spread workers so they do not all wake on the same tick */
    delay = NGX_HC_RECONCILE_INTERVAL + (ngx_pid * 17 + ngx_random()) % 1000;
    ngx_add_timer(ev, delay);
}

/*
 * Delay until the next probe for this peer:
 *   next = interval + U[0, jitter]   when jitter > 0
 *   next = interval                  when jitter == 0
 */
static ngx_msec_t
ngx_hc_peer_next_delay(ngx_hc_peer_t *value)
{
    ngx_msec_t  interval = value->interval ? value->interval
                                           : NGX_HC_DEFAULT_INTERVAL;
    ngx_msec_t  jitter   = value->jitter;

    if (jitter > 0) {
        return interval + (ngx_msec_t) (ngx_random() % (jitter + 1));
    }

    return interval;
}


/*
 * Copy scheduling / threshold parameters from a peer_ref into the SHM peer.
 * Zero fields in the ref mean "keep default":
 *   interval -> NGX_HC_DEFAULT_INTERVAL
 *   fails / passes -> 1
 *   jitter -> 0
 * Returns the effective interval (always > 0).
 */
static ngx_msec_t
ngx_hc_peer_apply_config(ngx_hc_peer_t *value, ngx_hc_peer_ref_t *peer_ref)
{
    ngx_msec_t    interval;
    ngx_uint_t    is_new;
    ngx_atomic_t  d, old;

    /*
     * A freshly slab-calloc'd peer has interval == 0.  After the first
     * apply_config it is always > 0.  Use that to apply mandatory only
     * once (initial down state), so later walks/reconciles do not wipe
     * rise/fall results.
     */
    is_new = (value->interval == 0);

    interval = peer_ref->interval ? peer_ref->interval
                                  : NGX_HC_DEFAULT_INTERVAL;

    value->interval = interval;
    value->jitter   = peer_ref->jitter;
    value->fails    = peer_ref->fails  ? peer_ref->fails  : 1;
    value->passes   = peer_ref->passes ? peer_ref->passes : 1;
    value->hc_id    = peer_ref->hc_id;

    if (is_new) {
        /* mandatory -> start down until first successful checks;
         * otherwise start up (down=0). */
        d = peer_ref->mandatory ? 1 : 0;
        for ( ;; ) {
            old = value->down;
            if (ngx_atomic_cmp_set(&value->down, old, d)) {
                break;
            }
        }
    }

    return interval;
}


/*
 * Apply the result of a finished probe to the peer fields and drop the
 * strong reference that was taken by the claim.
 * Caller must hold hash+timers mutexes and must have verified that
 * value->owner == ngx_pid (i.e. this is still the claiming worker).
 *
 * down is updated only when consecutive counters cross the configured
 * thresholds (passes / fails from the health_check directive):
 *   rise_count >= passes  -> down = 0
 *   fall_count >= fails   -> down = 1
 * Otherwise the current down state is left unchanged.
 */
static void
ngx_hc_peer_apply_result(ngx_hc_peer_t *value, ngx_int_t ok, ngx_msec_t now)
{
    ngx_uint_t    passes = value->passes ? value->passes : 1;
    ngx_uint_t    fails  = value->fails  ? value->fails  : 1;
    ngx_atomic_t  d, old;

    if (ok) {
        value->rise_count++;
        value->fall_count = 0;
    } else {
        value->fall_count++;
        value->rise_count = 0;
    }

    if (value->rise_count >= passes) {
        d = 0;
    } else if (value->fall_count >= fails) {
        d = 1;
    } else {
        d = value->down;   /* threshold not reached yet */
    }

    /* atomic store of the down flag (readers may observe it lock-free) */
    for ( ;; ) {
        old = value->down;
        if (ngx_atomic_cmp_set(&value->down, old, d)) {
            break;
        }
    }

    value->access_time = now;
    value->owner = NGX_INVALID_PID;
    value->owner_time = now;

    /* drop the strong ref taken by try_own / claim */
    if (value->refs > 0) {
        (void) ngx_atomic_fetch_add(&value->refs, -1);
    }
}


/*
 * Probe completion: update counters, clear owner, drop the claim ref,
 * and requeue in the timer tree only if the peer is still part of the
 * current generation.
 *
 * Stale (removed) peers are left without a timer so the next reconcile
 * can free them once refs reach zero.
 *
 * Because the claim itself incremented refs, this function is always
 * safe even if it arrives extremely late: the object cannot have been
 * freed while the ref was held (while the zone still exists).
 *
 * Locks both hash and timers (hash first).
 *
 * IMPORTANT - zone destruction safety:
 * If the shared zone has already been destroyed/unmapped (reload that
 * recreated the zone, or process shutdown), the peer/ctx pointers may
 * point into unmapped memory.  Any access would be a use-after-free.
 * The null checks below only protect against a NULL ctx or a
 * partially-cleared ctx; they cannot protect against a dangling
 * (unmapped) ctx.  Callers must not invoke this with a ctx that has
 * already been unmapped.  In normal nginx lifecycle (old workers exit
 * promptly) this does not arise.  When we do return early the leaked
 * claim/ref is irrelevant because the whole slab is gone.
 */
void
ngx_hc_check_finished(ngx_hc_shm_ctx_t *ctx, ngx_slab_pool_t *pool,
                      ngx_hc_peer_t *value, ngx_int_t ok)
{
    ngx_msec_t  now;

    if (value == NULL) {
        return;
    }

    /*
     * Zone already gone (or never fully initialised) -> do not touch
     * *value at all.  Note: this cannot protect against a dangling
     * ctx pointer; see the comment above.
     */
    if (ctx == NULL || ctx->timers == NULL || ctx->hash == NULL) {
        return;
    }

    now = ngx_current_msec;

    /* lock order: hash -> timers (consistent with all other multi-lock paths) */
    ngx_shmtx_lock(&ctx->hash->mutex);
    ngx_shmtx_lock(&ctx->timers->mutex);

    /*
     * Only the worker that successfully claimed the peer may finish it.
     * If ownership was already cleared (force-recovery of a dead worker,
     * or a duplicate/erroneous call) we must not touch counters, refs
     * or the timer tree - doing so would under-count refs or corrupt
     * state belonging to a different claim.
     */
    if (value->owner != ngx_pid) {
        ngx_shmtx_unlock(&ctx->timers->mutex);
        ngx_shmtx_unlock(&ctx->hash->mutex);
        return;
    }

    ngx_hc_peer_apply_result(value, ok, now);

    /*
     * Only requeue if the peer still belongs to the current generation.
     * A mismatched generation means the peer was removed from the upstream
     * list; leaving it without a timer lets the next reconcile free it
     * promptly and prevents zombie peers.
     */
    if (value->generation == (ngx_uint_t) ctx->generation) {
        /*
         * Requeue with interval + optional jitter from health_check config.
         * When jitter is 0 the helper falls back to [interval/2, interval]
         * spread to avoid thundering-herd on simultaneous probe completion.
         */
        value->next_check = now + ngx_hc_peer_next_delay(value);
        (void) ngx_hc_timer_add_locked(ctx->timers, pool, value);
    }

    ngx_shmtx_unlock(&ctx->timers->mutex);
    ngx_shmtx_unlock(&ctx->hash->mutex);
}

/*
 * Start both timers for this module's run context.
 */
void
ngx_hc_start_timers(ngx_cycle_t *cycle, ngx_hc_run_t *run)
{
    ngx_hc_shm_ctx_t  *ctx;

    if (run == NULL || run->zone == NULL) {
        return;
    }

    /* non-zero epoch: in-flight probes may touch SHM */
    run->epoch++;
    if (run->epoch == 0) {
        run->epoch = 1;
    }

    if (run->check_ev.timer_set) {
        ngx_del_timer(&run->check_ev);
    }
    if (run->reconcile_ev.timer_set) {
        ngx_del_timer(&run->reconcile_ev);
    }

    ctx = run->zone->data;
    if (ctx && ctx->workers) {
        ngx_core_conf_t  *ccf;
        ngx_uint_t        nw;

        /*
         * Cycle is live here: safe to read worker_processes and shrink
         * nworkers from the allocation capacity down to the real count.
         */
        ccf = (ngx_core_conf_t *) ngx_get_conf(cycle->conf_ctx,
                                               ngx_core_module);
        nw = (ccf && ccf->worker_processes > 0)
             ? (ngx_uint_t) ccf->worker_processes : 1;
        if (nw > NGX_HC_WORKERS_MAX) {
            if (ngx_worker == 0) {
                ngx_log_error(NGX_LOG_WARN, cycle->log, 0,
                              "hc: worker_processes=%ui exceeds "
                              "NGX_HC_WORKERS_MAX=%ui, per-worker stats "
                              "limited to first %ui workers",
                              nw, (ngx_uint_t) NGX_HC_WORKERS_MAX,
                              (ngx_uint_t) NGX_HC_WORKERS_MAX);
            }
            nw = NGX_HC_WORKERS_MAX;
        }

        /* all workers write the same value; no need for atomics */
        ctx->nworkers = nw;

        if (ngx_worker < nw) {
            ctx->workers[ngx_worker].pid = (ngx_atomic_t) ngx_pid;
        }
    }

    ngx_memzero(&run->check_ev, sizeof(ngx_event_t));
    run->check_ev.handler = ngx_hc_check_timer_handler;
    run->check_ev.data = run;
    run->check_ev.log = cycle->log;
    ngx_add_timer(&run->check_ev, NGX_HC_CHECK_TICK);

    ngx_memzero(&run->reconcile_ev, sizeof(ngx_event_t));
    run->reconcile_ev.handler = ngx_hc_reconcile_timer_handler;
    run->reconcile_ev.data = run;
    run->reconcile_ev.log = cycle->log;

    /* run first reconcile immediately to populate the peer set */
    ngx_hc_reconcile_timer_handler(&run->reconcile_ev);
}


void
ngx_hc_stop_run(ngx_hc_run_t *run)
{
    if (run == NULL) {
        return;
    }

    /* invalidate first so late probe callbacks skip SHM */
    run->epoch = 0;

    if (run->check_ev.timer_set) {
        ngx_del_timer(&run->check_ev);
    }
    if (run->reconcile_ev.timer_set) {
        ngx_del_timer(&run->reconcile_ev);
    }

    run->check_ev.handler = NULL;
    run->reconcile_ev.handler = NULL;
}

/* ================================================================== */
/*  Zone init                                                         */
/* ================================================================== */

/*
 * First-time zone setup: allocate ctx, hash, timer tree in slab.
 * On reload, reattach existing data.
 */
ngx_int_t
ngx_hc_init_zone(ngx_shm_zone_t *shm_zone, void *data)
{
    ngx_uint_t         buckets;
    ngx_slab_pool_t   *pool;
    ngx_hc_shm_ctx_t  *ctx;

    pool = (ngx_slab_pool_t *) shm_zone->shm.addr;

    if (data) {
        shm_zone->data = data;
        return NGX_OK;
    }

    buckets = ngx_hc_hash_calc_buckets(shm_zone->shm.size);
    if (buckets == 0) {
        ngx_log_error(NGX_LOG_EMERG, shm_zone->shm.log, 0,
                      "hc: zone \"%V\" too small", &shm_zone->shm.name);
        return NGX_ERROR;
    }

    ctx = ngx_slab_calloc(pool, sizeof(ngx_hc_shm_ctx_t));
    if (ctx == NULL) {
        ngx_log_error(NGX_LOG_ERR, shm_zone->shm.log, 0,
                      "hc: slab alloc failed for zone ctx \"%V\"",
                      &shm_zone->shm.name);
        return NGX_ERROR;
    }

    ctx->hash = ngx_hc_hash_init(pool, buckets);
    if (ctx->hash == NULL) {
        ngx_log_error(NGX_LOG_ERR, shm_zone->shm.log, 0,
                      "hc: slab alloc failed for hash in zone \"%V\"",
                      &shm_zone->shm.name);
        ngx_slab_free(pool, ctx);
        return NGX_ERROR;
    }

    ctx->timers = ngx_hc_timer_tree_init(pool);
    if (ctx->timers == NULL) {
        ngx_log_error(NGX_LOG_ERR, shm_zone->shm.log, 0,
                      "hc: slab alloc failed for timers in zone \"%V\"",
                      &shm_zone->shm.name);
        /* destroy the already-created hash */
        ngx_shmtx_destroy(&ctx->hash->mutex);
        ngx_slab_free(pool, ctx->hash->buckets);
        ngx_slab_free(pool, ctx->hash);
        ngx_slab_free(pool, ctx);
        return NGX_ERROR;
    }

    ctx->peer_count = 0;
    ctx->generation = 0;
    ctx->last_reconcile = 0;
    ctx->reconcile_in_progress = 0;
    ctx->reconcile_start = 0;
    ctx->reconcile_owner = NGX_INVALID_PID;
    ctx->workers = NULL;
    ctx->nworkers = 0;

    /*
     * Do NOT call ngx_get_conf(ngx_cycle->conf_ctx, ...) here: during
     * ngx_init_cycle zone init, ngx_cycle still points at the old/temp
     * cycle and conf_ctx may be NULL -> SEGV.
     * Allocate a fixed-capacity table; start_timers publishes the real
     * worker_processes count once the cycle is live.
     */
    ctx->workers = ngx_slab_calloc(pool,
                                   NGX_HC_WORKERS_MAX
                                   * sizeof(ngx_hc_worker_slot_t));
    if (ctx->workers == NULL) {
        ngx_log_error(NGX_LOG_ERR, shm_zone->shm.log, 0,
                      "hc: slab alloc failed for worker slots in zone \"%V\"",
                      &shm_zone->shm.name);
        ngx_shmtx_destroy(&ctx->timers->mutex);
        ngx_slab_free(pool, ctx->timers);
        ngx_shmtx_destroy(&ctx->hash->mutex);
        ngx_slab_free(pool, ctx->hash->buckets);
        ngx_slab_free(pool, ctx->hash);
        ngx_slab_free(pool, ctx);
        return NGX_ERROR;
    }
    /* capacity until start_timers sets the real count */
    ctx->nworkers = NGX_HC_WORKERS_MAX;

    shm_zone->data = ctx;

    ngx_log_error(NGX_LOG_INFO, shm_zone->shm.log, 0,
                  "hc: zone \"%V\" ready buckets=%ui workers_cap=%ui",
                  &shm_zone->shm.name, buckets, (ngx_uint_t) NGX_HC_WORKERS_MAX);
    return NGX_OK;
}


/* ================================================================== */
/*  Status report                                                     */
/* ================================================================== */

/*
 * Approximate per-peer footprint used for "used/free" estimates.
 * Matches the cost model in ngx_hc_hash_calc_buckets().
 */
#define NGX_HC_REPORT_PER_PEER  \
    (sizeof(ngx_hc_hash_node_t) + sizeof(ngx_hc_peer_t)  \
     + sizeof(ngx_hc_timer_node_t) + 64)

/* compact size: 64m / 512k / 1234 */
static u_char *
ngx_hc_report_size(u_char *p, u_char *last, size_t n)
{
    if (n >= 1024 * 1024) {
        return ngx_slprintf(p, last, "%uzm", n / (1024 * 1024));
    }
    if (n >= 1024) {
        return ngx_slprintf(p, last, "%uzk", n / 1024);
    }
    return ngx_slprintf(p, last, "%uz", n);
}

size_t
ngx_hc_shm_report(ngx_shm_zone_t *zone, u_char *buf, size_t size,
                  ngx_uint_t shm_generation)
{
    u_char               *p, *last;
    ngx_uint_t            i, w, peers, buckets, nworkers;
    ngx_atomic_int_t      peer_count;
    size_t                total, used, free_est, header, max_peers;
    ngx_hc_shm_ctx_t     *ctx;
    ngx_hc_hash_t        *h;
    ngx_hc_hash_node_t   *node;
    ngx_hc_peer_t        *peer;
    u_char                addr[NGX_SOCKADDR_STRLEN];
    size_t                addr_len;
    ngx_pid_t             owner, r_owner;
    ngx_atomic_int_t      down, refs;
    ngx_int_t             r_in_progress;
    ngx_hc_worker_slot_t *workers;
    u_char                probing[NGX_HC_WORKERS_MAX];
    u_char                workers_ok;

    if (zone == NULL || buf == NULL || size == 0) {
        return 0;
    }

    p = buf;
    last = buf + size;

    ctx = zone->data;
    if (ctx == NULL || ctx->hash == NULL || ctx->hash->buckets == NULL) {
        p = ngx_slprintf(p, last, "healthcheck shm: zone not initialised\n");
        goto done;
    }

    h = ctx->hash;
    total = zone->shm.size;
    buckets = h->size;
    if (buckets == 0) {
        p = ngx_slprintf(p, last, "healthcheck shm: bad hash\n");
        goto done;
    }

    peer_count = ctx->peer_count;

    /*
     * Workers array lives in the same SHM segment.  Validate pointer and
     * count so a stale zone (module upgrade + reload without zone recreate)
     * cannot SEGV the report handler.
     */
    workers = ctx->workers;
    nworkers = ctx->nworkers;
    workers_ok = 0;

    if (workers != NULL && nworkers > 0 && nworkers <= NGX_HC_WORKERS_MAX
        && total > 0 && zone->shm.addr != NULL)
    {
        u_char *shm_start = zone->shm.addr;
        u_char *shm_end   = shm_start + total;
        u_char *w_start   = (u_char *) workers;
        u_char *w_end     = w_start + nworkers * sizeof(ngx_hc_worker_slot_t);

        if (w_start >= shm_start && w_end <= shm_end && w_start < w_end) {
            workers_ok = 1;
        }
    }

    if (!workers_ok) {
        workers = NULL;
        nworkers = 0;
    }

    header = sizeof(ngx_hc_shm_ctx_t) + sizeof(ngx_hc_hash_t)
           + sizeof(ngx_hc_timer_tree_t)
           + buckets * sizeof(ngx_hc_hash_node_t *)
           + nworkers * sizeof(ngx_hc_worker_slot_t);
    used = header + (size_t) peer_count * NGX_HC_REPORT_PER_PEER;
    if (used > total) {
        used = total;
    }
    free_est = total - used;

    max_peers = peer_count + free_est / NGX_HC_REPORT_PER_PEER;
    if (max_peers < (size_t) peer_count) {
        max_peers = (size_t) peer_count;
    }

    p = ngx_slprintf(p, last, "healthcheck shm \"%V\"\n  size=",
                     &zone->shm.name);
    p = ngx_hc_report_size(p, last, total);
    p = ngx_slprintf(p, last, " used~");
    p = ngx_hc_report_size(p, last, used);
    p = ngx_slprintf(p, last, " free~");
    p = ngx_hc_report_size(p, last, free_est);
    p = ngx_slprintf(p, last,
                     " peers=%A/~%uz buckets=%ui gen=%A shm_gen=%ui workers=%ui\n",
                     peer_count, max_peers, buckets,
                     ctx->generation, shm_generation, nworkers);

    if (p >= last) {
        goto done;
    }

    if (ctx->timers == NULL) {
        p = ngx_slprintf(p, last, "healthcheck shm: timers not ready\n");
        goto done;
    }

    ngx_memzero(probing, sizeof(probing));

    peers = 0;
    /* lock order: hash -> timers (same as all other multi-lock paths) */
    ngx_shmtx_lock(&h->mutex);
    ngx_shmtx_lock(&ctx->timers->mutex);

    r_in_progress = (ngx_int_t) ctx->reconcile_in_progress;
    r_owner = ctx->reconcile_owner;

    /* pass 1: which workers currently own a peer */
    if (workers_ok) {
        for (i = 0; i < buckets; i++) {
            for (node = h->buckets[i]; node; node = node->next) {
                peer = node->peer;
                if (peer == NULL) {
                    continue;
                }
                owner = peer->owner;
                if (owner != NGX_INVALID_PID) {
                    for (w = 0; w < nworkers; w++) {
                        if ((ngx_pid_t) workers[w].pid == owner) {
                            probing[w] = 1;
                            break;
                        }
                    }
                }
            }
        }
    }

    /* worker counters line */
    if (workers_ok && p < last) {
        p = ngx_slprintf(p, last, "  ");
        for (w = 0; w < nworkers; w++) {
            ngx_atomic_int_t  c, wk;
            ngx_pid_t         wpid;
            const char       *tag;

            c    = workers[w].checks;
            wk   = workers[w].walks;
            wpid = (ngx_pid_t) workers[w].pid;

            tag = "";
            if (r_in_progress && wpid != 0 && wpid == r_owner) {
                tag = "[r]";
            } else if (probing[w]) {
                tag = "[p]";
            }

            if (w == 0) {
                p = ngx_slprintf(p, last, "w%ui:%A/%A%s", w, c, wk, tag);
            } else {
                p = ngx_slprintf(p, last, " w%ui:%A/%A%s", w, c, wk, tag);
            }

            if (p >= last) {
                break;
            }
        }
        if (p < last) {
            p = ngx_slprintf(p, last, "\n");
        }
    }

    if (p < last) {
        p = ngx_slprintf(p, last, "\npeers:\n");
    }

    if (p >= last) {
        ngx_shmtx_unlock(&ctx->timers->mutex);
        ngx_shmtx_unlock(&h->mutex);
        goto truncated;
    }

    /* pass 2: peer lines */
    for (i = 0; i < buckets; i++) {
        for (node = h->buckets[i]; node; node = node->next) {
            ngx_str_t  up;

            peer = node->peer;
            if (peer == NULL) {
                continue;
            }

            peers++;

            addr_len = 0;
            if (node->socklen > 0
                && node->socklen <= sizeof(struct sockaddr_storage))
            {
                addr_len = ngx_sock_ntop((struct sockaddr *) &node->sockaddr,
                                         node->socklen, addr,
                                         NGX_SOCKADDR_STRLEN, 1);
            }

            owner = peer->owner;
            down  = peer->down;
            refs  = peer->refs;

            up = node->upstream;
            if (up.data == NULL) {
                up.len = 0;
            }

            if (owner != NGX_INVALID_PID) {
                p = ngx_slprintf(p, last,
                                 "  %*s up=%V hc=%ui checking(%P) down=%A refs=%A "
                                 "int=%M jit=%M f=%ui/%ui p=%ui/%ui\n",
                                 (int) addr_len, addr,
                                 &up, peer->hc_id, owner, down, refs,
                                 peer->interval, peer->jitter,
                                 peer->fall_count, peer->fails,
                                 peer->rise_count, peer->passes);
            } else {
                p = ngx_slprintf(p, last,
                                 "  %*s up=%V hc=%ui free down=%A refs=%A "
                                 "int=%M jit=%M f=%ui/%ui p=%ui/%ui\n",
                                 (int) addr_len, addr,
                                 &up, peer->hc_id, down, refs,
                                 peer->interval, peer->jitter,
                                 peer->fall_count, peer->fails,
                                 peer->rise_count, peer->passes);
            }

            if (p >= last) {
                ngx_shmtx_unlock(&ctx->timers->mutex);
                ngx_shmtx_unlock(&h->mutex);
                goto truncated;
            }
        }
    }

    ngx_shmtx_unlock(&ctx->timers->mutex);
    ngx_shmtx_unlock(&h->mutex);

    if (peers == 0 && p < last) {
        p = ngx_slprintf(p, last, "  (none)\n");
    }

    goto done;

truncated:
    if (size > 20) {
        p = ngx_slprintf(last - 18, last, "\n... truncated\n");
    }

done:
    if (size > 0) {
        if (p >= last) {
            p = last - 1;
        }
        *p = '\0';
    }

    return (size_t) (p - buf);
}
