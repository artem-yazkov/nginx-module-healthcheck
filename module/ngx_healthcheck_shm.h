#include "ngx_http_healthcheck_module.h"


static ngx_int_t  ngx_http_healthcheck_postconfiguration(ngx_conf_t *cf);
static void      *ngx_http_healthcheck_create_main_conf(ngx_conf_t *cf);
static ngx_int_t  ngx_http_healthcheck_init_zone(ngx_shm_zone_t *zone, void *data);

static void       ngx_healthcheck_rbtree_insert_value(ngx_rbtree_node_t *temp,
                                                      ngx_rbtree_node_t *node,
                                                      ngx_rbtree_node_t *sentinel);
static ngx_healthcheck_peer_slot_t *
                  ngx_healthcheck_rbtree_lookup(ngx_healthcheck_shm_t *shm,
                                                struct sockaddr *sa,
                                                socklen_t socklen);

static ngx_uint_t ngx_healthcheck_count_checks_for_upstream(
                    ngx_array_t *healthchecks,
                    ngx_http_upstream_srv_conf_t *us);

static ngx_int_t  ngx_healthcheck_fill_from_upstream(
                    ngx_healthcheck_shm_t *shm,
                    ngx_http_upstream_srv_conf_t *us,
                    ngx_uint_t nchecks,
                    ngx_log_t *log);

