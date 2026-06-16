//ngx_inet_get_port(struct sockaddr *sa);

#include "ngx_healthcheck_requests.h"

struct ngx_healthcheck_reqmng_s {
    ngx_healthcheck_reqmng_conf_t conf;
    ngx_event_t                   timer;
};

static void
_hc_timer_wait(ngx_event_t *ev)
{
    ngx_healthcheck_reqmng_t *reqmng = ev->data;

    ngx_log_error(NGX_LOG_WARN, ev->log, 0, "_hc_timer_wait");
    ngx_add_timer(&reqmng->timer, 2000);
}

ngx_int_t
ngx_healthcheck_reqmng_init(ngx_healthcheck_reqmng_t **reqmng, ngx_healthcheck_reqmng_conf_t *conf)
{
    *reqmng = ngx_pcalloc(conf->cycle->pool, sizeof(ngx_healthcheck_reqmng_t));
    if (! *reqmng) {
        ngx_log_error(NGX_LOG_EMERG, conf->cycle->log, 0, "ngx_pcalloc allocation failed");
        return NGX_ERROR;
    }
    (*reqmng)->conf = *conf;
    (*reqmng)->timer = (ngx_event_t) {
        .log = conf->cycle->log,
        .handler = _hc_timer_wait,
        .data = *reqmng };
    ngx_add_timer(&(*reqmng)->timer, 2000);

    return NGX_OK;
}

ngx_int_t
ngx_healthcheck_reqmng_destroy(ngx_healthcheck_reqmng_t *reqmng)
{
    return NGX_OK;
}
