#ifndef NGX_HEALTHCHECK_CONF_H
#define NGX_HEALTHCHECK_CONF_H

#include <ngx_config.h>
#include <ngx_core.h>
#include <ngx_http.h>
#include <ngx_http_upstream.h>
#include <ngx_stream.h>
#include <ngx_stream_upstream.h>
#include <ngx_regex.h>
#include <ngx_event_openssl.h>

#include "ngx_healthcheck_shm.h"

#define NGX_HEALTHCHECK_PROTO_UNSET     0
#define NGX_HEALTHCHECK_PROTO_UDP       1
#define NGX_HEALTHCHECK_PROTO_TCP       2
#define NGX_HEALTHCHECK_PROTO_TLS       3
#define NGX_HEALTHCHECK_PROTO_HTTP      4
#define NGX_HEALTHCHECK_PROTO_HTTPS     5
#define NGX_HEALTHCHECK_PROTO_GRPC      6
#define NGX_HEALTHCHECK_PROTO_GRPCS     7


#define NGX_HEALTHCHECK_CMP_PE          0   /* present     */
#define NGX_HEALTHCHECK_CMP_NP          1   /* not present */
#define NGX_HEALTHCHECK_CMP_EQ          2   /* equal       */
#define NGX_HEALTHCHECK_CMP_NE          3   /* not equal   */
#define NGX_HEALTHCHECK_CMP_LK          4   /* like        */
#define NGX_HEALTHCHECK_CMP_NL          5   /* not like    */



typedef struct ngx_healthcheck_upstream_rbnode_s {
    ngx_rbtree_node_t  node;
    ngx_array_t        hcs;
} ngx_healthcheck_upstream_rbnode_t;


typedef struct ngx_healthcheck_http_match_s {
    ngx_str_t     name;
    ngx_array_t   stat_codes_min;
    ngx_array_t   stat_codes_max;
    ngx_array_t   stat_codes_not;
    ngx_array_t   head_names;
    ngx_array_t   head_vals;
    ngx_array_t   head_vals_re;
    ngx_array_t   head_cmp;
    ngx_array_t   body_vals;
    ngx_array_t   body_vals_re;
    ngx_array_t   body_cmp;
} ngx_healthcheck_http_match_t;

typedef struct ngx_healthcheck_http_hc_s {
    ngx_uint_t    type;
    ngx_msec_t    interval;
    ngx_msec_t    jitter;
    ngx_uint_t    fails;
    ngx_uint_t    passes;
    ngx_uint_t    mandatory;
    ngx_uint_t    persistent;
    ngx_uint_t    port;
    ngx_str_t     match_name;
    ngx_str_t     uri;
    ngx_msec_t    keepalive;

    ngx_str_t                    *cf_file;
    ngx_uint_t                    cf_line;
    ngx_regex_t                  *regex_h1_status;
    ngx_regex_t                  *regex_h1_header;

    ngx_healthcheck_http_match_t *match;
    ngx_http_upstream_srv_conf_t *upstream;
    ngx_http_core_loc_conf_t     *clc;
} ngx_healthcheck_http_hc_t;

typedef struct ngx_healthcheck_http_loc_s {
    ngx_flag_t fl_report;
} ngx_healthcheck_http_loc_t;

#if (NGX_HEALTHCHECK_STRESS)

/*
 * Process-local stress-test configuration and runtime state.
 * Enabled only when the module is built with -DNGX_HEALTHCHECK_STRESS
 * and the "health_check_stress" directive is present in the config.
 *
 * peers     - how many fake peers to inject on each walk
 * delay     - stub probe timer duration in on_healthcheck (msec)
 * overlap   - percent (0..100) of new batch that reuses previous peers
 * interval  - interval written into each peer_ref / peer object
 *
 * next_idx  - next sequential address index (1 -> 127.0.0.1, ...)
 * prev_idxs - indices emitted on the previous walk (for overlap)
 * prev_count- number of valid entries in prev_idxs
 */
typedef struct {
    ngx_uint_t    peers;
    ngx_msec_t    delay;
    ngx_uint_t    overlap;
    ngx_msec_t    interval;

    ngx_uint_t    next_idx;
    ngx_uint_t    prev_count;
    ngx_uint_t   *prev_idxs;
    ngx_str_t     upstream_name;
} ngx_hc_stress_conf_t;

#endif

typedef struct ngx_healthcheck_http_main_s {
    ngx_array_t       healthchecks;
    ngx_array_t       matches;
    ngx_rbtree_t      upstreams_hcs;
    ngx_rbtree_node_t upstreams_hcs_se;
    ngx_regex_t      *regex_h1_status;
    ngx_regex_t      *regex_h1_header;
    ngx_str_t         shm_name;
    size_t            shm_size;
    ngx_shm_zone_t   *shm;
    ngx_hc_run_t      shm_run;
    ngx_ssl_t         ssl;
#if (NGX_HEALTHCHECK_STRESS)
    ngx_hc_stress_conf_t  stress;
    ngx_flag_t            stress_enabled;
#endif
} ngx_healthcheck_http_main_t;




typedef struct ngx_healthcheck_stream_match_s {
    ngx_str_t     name;
    ngx_str_t     send;
    ngx_array_t   expect;
    ngx_array_t   expect_re;
    ngx_array_t   expect_cmp;
} ngx_healthcheck_stream_match_t;

typedef struct ngx_healthcheck_stream_hc_s {
    ngx_uint_t    type;
    ngx_msec_t    interval;
    ngx_msec_t    jitter;
    ngx_uint_t    fails;
    ngx_uint_t    passes;
    ngx_uint_t    mandatory;
    ngx_uint_t    persistent;
    ngx_uint_t    port;
    ngx_str_t     match_name;
    ngx_str_t     upstream_name;

    ngx_str_t                      *cf_file;
    ngx_uint_t                      cf_line;

    ngx_healthcheck_stream_match_t *match;
    ngx_stream_upstream_srv_conf_t *upstream;
    ngx_stream_core_srv_conf_t     *csc;
} ngx_healthcheck_stream_hc_t;

typedef struct ngx_healthcheck_stream_srv_s {
    ngx_flag_t fl_report;
} ngx_healthcheck_stream_srv_t;

typedef struct ngx_healthcheck_stream_main_s {
    ngx_array_t       healthchecks;
    ngx_array_t       matches;
    ngx_rbtree_t      upstreams_hcs;
    ngx_rbtree_node_t upstreams_hcs_se;
    ngx_str_t         shm_name;
    size_t            shm_size;
    ngx_shm_zone_t   *shm;
    ngx_hc_run_t      shm_run;
    ngx_ssl_t         ssl;
#if (NGX_HEALTHCHECK_STRESS)
    ngx_hc_stress_conf_t  stress;
    ngx_flag_t            stress_enabled;
#endif
} ngx_healthcheck_stream_main_t;

ngx_int_t
ngx_healthcheck_strcasecmp_str(ngx_str_t *left, ngx_str_t *right);

void *
ngx_healthcheck_uphc_insert(ngx_pool_t *pool, ngx_rbtree_t *tree, void *upstream, void *hc);

ngx_array_t *
ngx_healthcheck_uphc_lookup(ngx_rbtree_t *tree, void *upstream);

/*
 * Lookup HCs by upstream host name (process-local tree).
 * Used from on_healthcheck where the SHM peer has no valid upstream
 * pointer (process-local pointers must not be stored in SHM).
 * is_http != 0 -> treat keys as ngx_http_upstream_srv_conf_t*,
 * otherwise as ngx_stream_upstream_srv_conf_t*.
 */
ngx_array_t *
ngx_healthcheck_uphc_lookup_by_name(ngx_rbtree_t *tree, ngx_str_t *name,
                                    ngx_uint_t is_http);

#endif
