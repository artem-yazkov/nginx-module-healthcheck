#include "ngx_healthcheck_shm.h"

void ngx_http_healthcheck_add_peer(
        ngx_conf_t *cf, ngx_http_upstream_srv_conf_t *us, ngx_http_upstream_rr_peer_t *peer)
{
    // main_conf = ngx_cycle_get_module_main_conf(ngx_cycle, ngx_http_your_module);
    // ngx_stream_cycle_get_module_main_conf(cycle, module).

    //u_char s_addr[NGX_SOCKADDR_STRLEN];
    //size_t s_addr_len = ngx_sock_ntop(peer->sockaddr, peer->socklen, addr, NGX_SOCKADDR_STRLEN, 1);

    //ngx_log_error(NGX_LOG_WARN, cf->log, 0, "add http peer: \"%V\", \"%V\"", &us->host, &peer->name);
}


ngx_uint_t ngx_http_healthcheck_is_peer_down(
        ngx_http_upstream_rr_peers_t *peers, ngx_http_upstream_rr_peer_t *peer)
{
    ngx_log_error(NGX_LOG_WARN, ngx_cycle->log, 0, "is http peer down: \"%V\", \"%V\"", peers->name, &peer->name);

    return (peer->name.data[peer->name.len - 1] - '0') % 2;
}

void ngx_stream_healthcheck_add_peer(
        ngx_conf_t *cf, ngx_stream_upstream_srv_conf_t *us, ngx_stream_upstream_rr_peer_t *peer)
{
    //ngx_log_error(NGX_LOG_WARN, cf->log, 0, "add stream peer: \"%V\", \"%V\"", &us->host, &peer->name);
}


ngx_uint_t ngx_stream_healthcheck_is_peer_down(
        ngx_stream_upstream_rr_peers_t *peers, ngx_stream_upstream_rr_peer_t *peer)
{
    ngx_log_error(NGX_LOG_WARN, ngx_cycle->log, 0, "is stream peer down: \"%V\", \"%V\"", peers->name, &peer->name);

    return (peer->name.data[peer->name.len - 1] - '0') % 2;
}

/*
 * ============================================================================
 * ngx_hc_core.c – hash, timer tree, reconcile, schedulers
 * ============================================================================
 */

//extern ngx_int_t  ngx_worker_processes;

/* ------------------------------------------------------------------ */
/*  Internal structures                                               */
/* ------------------------------------------------------------------ */

typedef struct ngx_hc_hash_node_s  ngx_hc_hash_node_t;

struct ngx_hc_hash_node_s {
    ngx_hc_hash_node_t     *next;
    ngx_str_t               upstream;
    struct sockaddr_storage sockaddr;
    socklen_t               socklen;
    ngx_hc_value_t         *value;
};

typedef struct {
    ngx_uint_t              size;
    ngx_hc_hash_node_t    **buckets;
    ngx_shmtx_t             mutex;
    ngx_shmtx_sh_t          lock;
} ngx_hc_hash_t;

typedef struct {
    ngx_rbtree_node_t       node;       /* must be first */
    ngx_hc_value_t         *value;
} ngx_hc_timer_node_t;

typedef struct {
    ngx_rbtree_t            rbtree;
    ngx_rbtree_node_t       sentinel;
    ngx_shmtx_t             mutex;
    ngx_shmtx_sh_t          lock;
} ngx_hc_timer_tree_t;

struct ngx_hc_shm_ctx_s {
    ngx_hc_hash_t          *hash;
    ngx_hc_timer_tree_t    *timers;
    ngx_atomic_t            peer_count;
    ngx_atomic_t            generation;
    ngx_atomic_t            last_reconcile;
};

typedef struct {
    ngx_str_t               upstream;
    struct sockaddr        *sockaddr;
    socklen_t               socklen;
} ngx_hc_key_t;

#define NGX_HC_RECONCILE_INTERVAL   15000
#define NGX_HC_CHECK_TICK           200
#define NGX_HC_CHECK_TICK_BUSY      50
#define NGX_HC_DUE_COUNT_LIMIT      512
#define NGX_HC_BATCH_MAX            128
#define NGX_HC_DEFAULT_INTERVAL     5000

/* ================================================================== */
/*  Key helpers                                                       */
/* ================================================================== */

/*
 * Compare two peer keys: sockaddr first (more unique), then upstream name.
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

    if (a->upstream.len != b->upstream.len) {
        return (a->upstream.len < b->upstream.len) ? -1 : 1;
    }

    return ngx_strncmp(a->upstream.data, b->upstream.data, a->upstream.len);
}

/*
 * CRC32 of upstream name + sockaddr.
 * ngx_crc32_update takes uint32_t * and returns void.
 */
static uint32_t
ngx_hc_key_hash(const ngx_hc_key_t *key)
{
    uint32_t  h;

    h = ngx_crc32_short(key->upstream.data, key->upstream.len);
    ngx_crc32_update(&h, (u_char *) key->sockaddr, key->socklen);
    return h;
}

/*
 * Round n up to the next power of two (ngx_align_power2 is not in nginx).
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
    cost = sizeof(ngx_hc_hash_node_t) + sizeof(ngx_hc_value_t) + 32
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
        return NULL;
    }

    h->size = buckets;
    h->buckets = ngx_slab_calloc(pool, buckets * sizeof(ngx_hc_hash_node_t *));
    if (h->buckets == NULL) {
        return NULL;
    }

#if !(NGX_HAVE_ATOMIC_OPS)
    file = ngx_slab_alloc(pool, 16);
    if (file) {
        ngx_sprintf(file, "hc_hash%Z");
    }
#endif

    if (ngx_shmtx_create(&h->mutex, &h->lock, file) != NGX_OK) {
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
    if (node->value) {
        ngx_slab_free(pool, node->value);
    }
    if (node->upstream.data) {
        ngx_slab_free(pool, node->upstream.data);
    }
    ngx_slab_free(pool, node);

    if (peer_count) {
        (void) ngx_atomic_fetch_add(peer_count, -1);
    }
}

/*
 * Insert peer uniquely. Returns existing or newly allocated value.
 */
static ngx_hc_value_t *
ngx_hc_hash_insert(ngx_hc_hash_t *h, ngx_slab_pool_t *pool,
                   ngx_str_t *upstream, struct sockaddr *sa, socklen_t socklen,
                   ngx_atomic_t *peer_count)
{
    uint32_t             idx;
    ngx_hc_hash_node_t  *node, *p;
    ngx_hc_key_t         key, tkey;
    ngx_hc_value_t      *value;

    key.upstream = *upstream;
    key.sockaddr = sa;
    key.socklen = socklen;
    idx = ngx_hc_key_hash(&key) & (h->size - 1);

    for (p = h->buckets[idx]; p; p = p->next) {
        tkey.upstream = p->upstream;
        tkey.sockaddr = (struct sockaddr *) &p->sockaddr;
        tkey.socklen = p->socklen;
        if (ngx_hc_key_cmp(&key, &tkey) == 0) {
            return p->value;
        }
    }

    node = ngx_slab_calloc(pool, sizeof(ngx_hc_hash_node_t));
    if (node == NULL) {
        return NULL;
    }

    node->upstream.data = ngx_slab_alloc(pool, upstream->len);
    if (node->upstream.data == NULL) {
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

    value = ngx_slab_calloc(pool, sizeof(ngx_hc_value_t));
    if (value == NULL) {
        ngx_slab_free(pool, node->upstream.data);
        ngx_slab_free(pool, node);
        return NULL;
    }
    ngx_memcpy(&value->sockaddr, sa, socklen);
    value->socklen = socklen;
    value->owner = NGX_INVALID_PID;

    node->value = value;
    node->next = h->buckets[idx];
    h->buckets[idx] = node;

    if (peer_count) {
        (void) ngx_atomic_fetch_add(peer_count, 1);
    }

    return value;
}

/*
 * Find value by upstream name + sockaddr. No lock – caller decides.
 */
ngx_hc_value_t *
ngx_hc_lookup(ngx_hc_shm_ctx_t *ctx, ngx_str_t *name,
              struct sockaddr *sa, socklen_t socklen)
{
    uint32_t             idx;
    ngx_hc_hash_node_t  *p;
    ngx_hc_key_t         key, tkey;
    ngx_hc_hash_t       *h;

    if (ctx == NULL || ctx->hash == NULL) {
        return NULL;
    }

    h = ctx->hash;
    key.upstream = *name;
    key.sockaddr = sa;
    key.socklen = socklen;
    idx = ngx_hc_key_hash(&key) & (h->size - 1);

    for (p = h->buckets[idx]; p; p = p->next) {
        tkey.upstream = p->upstream;
        tkey.sockaddr = (struct sockaddr *) &p->sockaddr;
        tkey.socklen = p->socklen;
        if (ngx_hc_key_cmp(&key, &tkey) == 0) {
            return p->value;
        }
    }

    return NULL;
}

/* ================================================================== */
/*  Timer tree                                                        */
/* ================================================================== */

/*
 * Create empty rbtree ordered by next_check (timer insert helper).
 */
static ngx_hc_timer_tree_t *
ngx_hc_timer_tree_init(ngx_slab_pool_t *pool)
{
    ngx_hc_timer_tree_t  *t;
    u_char               *file = NULL;

    t = ngx_slab_calloc(pool, sizeof(ngx_hc_timer_tree_t));
    if (t == NULL) {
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
        return NULL;
    }

    return t;
}

/*
 * Remove value from the timer tree if present (mutex must be held).
 */
static void
ngx_hc_timer_delete_locked(ngx_hc_timer_tree_t *t, ngx_slab_pool_t *pool,
                           ngx_hc_value_t *value)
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
 */
static ngx_int_t
ngx_hc_timer_add_locked(ngx_hc_timer_tree_t *t, ngx_slab_pool_t *pool,
                        ngx_hc_value_t *value)
{
    ngx_hc_timer_node_t  *tn;

    ngx_hc_timer_delete_locked(t, pool, value);

    tn = ngx_slab_alloc(pool, sizeof(ngx_hc_timer_node_t));
    if (tn == NULL) {
        return NGX_ERROR;
    }

    tn->node.key = value->next_check;
    tn->value = value;
    value->timer_node = &tn->node;
    ngx_rbtree_insert(&t->rbtree, &tn->node);
    return NGX_OK;
}

/*
 * Return the earliest due peer (next_check <= now), or NULL.
 */
static ngx_hc_value_t *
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

    return tn->value;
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
    ngx_rbtree_node_t   *node, *sentinel, *next;
    ngx_hc_timer_node_t *tn;
    ngx_uint_t           count = 0;

    sentinel = t->rbtree.sentinel;
    node = t->rbtree.root;
    if (node == sentinel) {
        return 0;
    }

    while (node->left != sentinel) {
        node = node->left;
    }

    while (node != sentinel && count < limit) {
        tn = (ngx_hc_timer_node_t *) node;
        if ((ngx_msec_t) tn->node.key > now) {
            break;
        }
        count++;

        if (node->right != sentinel) {
            node = node->right;
            while (node->left != sentinel) {
                node = node->left;
            }
        } else {
            for ( ;; ) {
                next = node->parent;
                if (next == sentinel || node == next->left) {
                    node = next;
                    break;
                }
                node = next;
            }
        }
    }

    return count;
}

/*
 * Share overdue work among workers: due/workers + small base, clamped.
 */
static ngx_uint_t
ngx_hc_dynamic_limit(ngx_uint_t due)
{
    ngx_core_conf_t *cc = (ngx_core_conf_t *) ngx_get_conf(ngx_cycle->conf_ctx, ngx_core_module);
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
 * OWNER_TIMEOUT must exceed the longest probe so live checks are not stolen.
 */
static ngx_int_t
ngx_hc_try_own(ngx_hc_value_t *value, ngx_msec_t now)
{
    if (value->owner != NGX_INVALID_PID
        && value->owner != ngx_pid
        && (now - value->owner_time) < NGX_HC_OWNER_TIMEOUT)
    {
        return 0;
    }

    value->owner = ngx_pid;
    value->owner_time = now;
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

/*
 * Callback from module walk: mark peer with current generation and
 * schedule it if it is new and not in-flight.
 */
static void
ngx_hc_mark_peer_cb(ngx_hc_peer_ref_t *peer, void *data)
{
    ngx_hc_mark_ctx_t  *mc = data;
    ngx_hc_value_t     *value;
    ngx_msec_t          now, interval;

    if (peer->name == NULL || peer->sockaddr == NULL) {
        return;
    }

    value = ngx_hc_hash_insert(mc->ctx->hash, mc->pool,
                               peer->name, peer->sockaddr, peer->socklen,
                               &mc->ctx->peer_count);
    if (value == NULL) {
        return;
    }

    value->generation = mc->gen;
    interval = peer->interval ? peer->interval : NGX_HC_DEFAULT_INTERVAL;

    if (value->timer_node == NULL && value->owner == NGX_INVALID_PID) {
        now = ngx_current_msec;
        value->interval = interval;
        value->next_check = now + (ngx_random() % interval);
        (void) ngx_hc_timer_add_locked(mc->ctx->timers, mc->pool, value);
    }
}

/*
 * Full sync with upstream peer lists + recovery of stuck in-flight peers.
 * Updates last_reconcile on success so other workers can skip.
 */
static void
ngx_hc_reconcile(ngx_hc_shm_ctx_t *ctx, ngx_slab_pool_t *pool,
                 ngx_hc_peer_walk_pt walk, void *walk_ctx)
{
    ngx_uint_t            b, gen;
    ngx_hc_hash_node_t  **pp, *node;
    ngx_hc_value_t       *value;
    ngx_hc_mark_ctx_t     mc;
    ngx_msec_t            now;

    if (ctx == NULL || walk == NULL) {
        return;
    }

    now = ngx_current_msec;

    ngx_shmtx_lock(&ctx->hash->mutex);
    ngx_shmtx_lock(&ctx->timers->mutex);

    gen = (ngx_uint_t) ngx_atomic_fetch_add(&ctx->generation, 1) + 1;
    if (gen == 0) {
        gen = 1;
        ctx->generation = 1;
    }

    mc.ctx = ctx;
    mc.pool = pool;
    mc.gen = gen;
    walk(walk_ctx, ngx_hc_mark_peer_cb, &mc);

    for (b = 0; b < ctx->hash->size; b++) {
        pp = &ctx->hash->buckets[b];

        while (*pp) {
            node = *pp;
            value = node->value;

            if (value == NULL || value->generation != gen) {
                if (value) {
                    ngx_hc_timer_delete_locked(ctx->timers, pool, value);
                }
                *pp = node->next;
                ngx_hc_hash_node_free(pool, node, &ctx->peer_count);
                continue;
            }

            /* stuck recovery after worker crash mid-check */
            if (value->timer_node == NULL
                && value->owner != NGX_INVALID_PID
                && (now - value->owner_time) > NGX_HC_OWNER_TIMEOUT)
            {
                value->owner = NGX_INVALID_PID;
                value->next_check = now;
                (void) ngx_hc_timer_add_locked(ctx->timers, pool, value);
            }

            pp = &node->next;
        }
    }

    ctx->last_reconcile = now;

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
 */
ngx_hc_value_t *
ngx_hc_add_peer(ngx_hc_shm_ctx_t *ctx, ngx_slab_pool_t *pool,
                ngx_hc_peer_ref_t *peer)
{
    ngx_hc_value_t  *value;
    ngx_msec_t       now, interval;

    if (ctx == NULL || peer == NULL || peer->name == NULL) {
        return NULL;
    }

    ngx_shmtx_lock(&ctx->hash->mutex);
    ngx_shmtx_lock(&ctx->timers->mutex);

    value = ngx_hc_hash_insert(ctx->hash, pool, peer->name,
                               peer->sockaddr, peer->socklen,
                               &ctx->peer_count);

    if (value && value->timer_node == NULL
        && value->owner == NGX_INVALID_PID)
    {
        now = ngx_current_msec;
        interval = peer->interval ? peer->interval : NGX_HC_DEFAULT_INTERVAL;
        value->interval = interval;
        value->next_check = now + (ngx_random() % interval);
        (void) ngx_hc_timer_add_locked(ctx->timers, pool, value);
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
 * Skips due-counting when the tree has nothing due (cheap leftmost peek).
 */
static void
ngx_hc_check_timer_handler(ngx_event_t *ev)
{
ngx_log_error(NGX_LOG_EMERG, ngx_cycle->log, 0, "hc: ngx_hc_check_timer_handler start", len, buf);
    ngx_hc_run_t       *run = ev->data;
    ngx_hc_shm_ctx_t   *ctx;
    ngx_slab_pool_t    *pool;
    ngx_hc_value_t     *value, *batch[NGX_HC_BATCH_MAX];
    ngx_msec_t          now, delay = NGX_HC_CHECK_TICK;
    ngx_uint_t          due, limit, n = 0, i;

    if (run->zone == NULL) {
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

    due = ngx_hc_timer_count_due_locked(ctx->timers, now,
                                        NGX_HC_DUE_COUNT_LIMIT);
    if (due >= NGX_HC_DUE_COUNT_LIMIT) {
        delay = NGX_HC_CHECK_TICK_BUSY;
    }

    limit = ngx_hc_dynamic_limit(due);

    while (n < limit) {
        value = ngx_hc_timer_get_due_locked(ctx->timers, now);
        if (value == NULL || !ngx_hc_try_own(value, now)) {
            break;
        }
        ngx_hc_timer_delete_locked(ctx->timers, pool, value);
        batch[n++] = value;
    }

    ngx_shmtx_unlock(&ctx->timers->mutex);

    for (i = 0; i < n; i++) {
        ngx_hc_start_check(ctx, pool, batch[i]);
    }

rearm:
    ngx_add_timer(ev, delay);
ngx_log_error(NGX_LOG_EMERG, ngx_cycle->log, 0, "hc: ngx_hc_check_timer_handler rearm", len, buf);
}

/*
 * Reconcile timer: skip if another worker finished recently;
 * otherwise run full reconcile. Rearm with per-worker jitter.
 */
static void
ngx_hc_reconcile_timer_handler(ngx_event_t *ev)
{
    ngx_hc_run_t      *run = ev->data;
    ngx_hc_shm_ctx_t  *ctx;
    ngx_slab_pool_t   *pool;
    ngx_msec_t         now, last, delay;

    if (run->zone == NULL || run->walk == NULL) {
        goto rearm;
    }

    ctx = run->zone->data;
    pool = (ngx_slab_pool_t *) run->zone->shm.addr;
    if (ctx == NULL || pool == NULL) {
        goto rearm;
    }

    now = ngx_current_msec;
    last = (ngx_msec_t) ctx->last_reconcile;

    if (last != 0 && (now - last) < NGX_HC_RECONCILE_INTERVAL) {
        goto rearm;
    }

    ngx_shmtx_lock(&ctx->hash->mutex);
    last = (ngx_msec_t) ctx->last_reconcile;
    if (last != 0 && (now - last) < NGX_HC_RECONCILE_INTERVAL) {
        ngx_shmtx_unlock(&ctx->hash->mutex);
        goto rearm;
    }
    ngx_shmtx_unlock(&ctx->hash->mutex);

    ngx_hc_reconcile(ctx, pool, run->walk, run->walk_ctx);

rearm:
    /* spread workers so they do not all wake on the same tick */
    delay = NGX_HC_RECONCILE_INTERVAL + (ngx_pid * 17 + ngx_random()) % 1000;
    ngx_add_timer(ev, delay);
}

/*
 * Probe completion: update counters, clear owner, requeue in timer tree.
 */
void
ngx_hc_check_finished(ngx_hc_shm_ctx_t *ctx, ngx_slab_pool_t *pool,
                      ngx_hc_value_t *value, ngx_int_t ok)
{
    ngx_msec_t  now = ngx_current_msec;

    if (ok) {
        value->rise_count++;
        value->fall_count = 0;
    } else {
        value->fall_count++;
        value->rise_count = 0;
    }

    value->access_time = now;
    value->next_check = now + value->interval;
    value->owner = NGX_INVALID_PID;

    if (ctx == NULL || ctx->timers == NULL) {
        return;
    }

    ngx_shmtx_lock(&ctx->timers->mutex);
    (void) ngx_hc_timer_add_locked(ctx->timers, pool, value);
    ngx_shmtx_unlock(&ctx->timers->mutex);
}

/*
 * Start both timers for this module's run context.
 */
void
ngx_hc_start_timers(ngx_cycle_t *cycle, ngx_hc_run_t *run)
{
    ngx_msec_t  delay;

    if (run == NULL || run->zone == NULL) {
        return;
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

    delay = NGX_HC_RECONCILE_INTERVAL + (ngx_pid * 17 + ngx_random()) % 1000;
    ngx_add_timer(&run->reconcile_ev, delay);
}

/*
 * Default stub; real TCP/HTTP probe replaces or overrides this.
 */
void
ngx_hc_start_check(ngx_hc_shm_ctx_t *ctx, ngx_slab_pool_t *pool, ngx_hc_value_t *value)
{
    u_char      buf[NGX_SOCKADDR_STRLEN];
    ngx_uint_t  len = ngx_sock_ntop((struct sockaddr *) &value->sockaddr,
                                     value->socklen, buf, sizeof(buf), 1);

    ngx_log_error(NGX_LOG_EMERG, ngx_cycle->log, 0, "hc: ngx_hc_start_check (%*s)", len, buf);

    //ngx_hc_check_finished(ctx, pool, value, 1);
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
        return NGX_ERROR;
    }

    ctx->hash = ngx_hc_hash_init(pool, buckets);
    if (ctx->hash == NULL) {
        return NGX_ERROR;
    }

    ctx->timers = ngx_hc_timer_tree_init(pool);
    if (ctx->timers == NULL) {
        return NGX_ERROR;
    }

    ctx->peer_count = 0;
    ctx->generation = 0;
    ctx->last_reconcile = 0;
    shm_zone->data = ctx;

    ngx_log_error(NGX_LOG_WARN, shm_zone->shm.log, 0,
                  "hc: zone \"%V\" ready buckets=%ui",
                  &shm_zone->shm.name, buckets);
    return NGX_OK;
}
