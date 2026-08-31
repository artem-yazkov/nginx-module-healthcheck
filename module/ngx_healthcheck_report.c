#include "ngx_healthcheck_report.h"
#include "ngx_healthcheck_conf.h"
#include "ngx_healthcheck_shm.h"

extern ngx_module_t ngx_http_healthcheck_module;
extern ngx_module_t ngx_stream_healthcheck_module;

extern ngx_uint_t   ngx_http_generation;
extern ngx_uint_t   ngx_stream_generation;

#define NGX_HC_REPORT_TEXT_BUF   (64 * 1024)
#define NGX_HC_REPORT_PROM_MIN   (64 * 1024)
#define NGX_HC_REPORT_PROM_MAX   (1024 * 1024)
#define NGX_HC_REPORT_PROM_PEER  1536

static const char ngx_hc_not_cfg[] = "healthcheck shm: not configured\n";
static const char ngx_hc_not_init[] = "healthcheck shm: zone not initialised\n";
static const char ngx_hc_bad_hash[] = "healthcheck shm: bad hash\n";
static const char ngx_hc_no_timers[] = "healthcheck shm: timers not ready\n";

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

static size_t
ngx_hc_format_text(ngx_hc_shm_snapshot_t *snap, u_char *buf, size_t size)
{
    u_char              *p, *last;
    ngx_uint_t           w, i;
    ngx_hc_snap_peer_t  *sp;

    if (buf == NULL || size == 0) {
        return 0;
    }

    p = buf;
    last = buf + size;

    if (snap == NULL || snap->status == NGX_HC_SNAP_NO_ZONE) {
        p = ngx_slprintf(p, last, "%s", ngx_hc_not_cfg);
        goto done;
    }

    if (snap->status == NGX_HC_SNAP_NOT_INIT) {
        p = ngx_slprintf(p, last, "%s", ngx_hc_not_init);
        goto done;
    }

    if (snap->status == NGX_HC_SNAP_BAD_HASH) {
        p = ngx_slprintf(p, last, "%s", ngx_hc_bad_hash);
        goto done;
    }

    p = ngx_slprintf(p, last, "healthcheck shm \"%V\"\n  size=",
                     &snap->zone_name);
    p = ngx_hc_report_size(p, last, snap->size);
    p = ngx_slprintf(p, last, " used~");
    p = ngx_hc_report_size(p, last, snap->used);
    p = ngx_slprintf(p, last, " free~");
    p = ngx_hc_report_size(p, last, snap->free_est);
    p = ngx_slprintf(p, last,
                     " peers=%A/~%uz buckets=%ui gen=%A shm_gen=%ui workers=%ui\n",
                     snap->peer_count, snap->max_peers, snap->buckets,
                     snap->generation, snap->shm_generation, snap->nworkers);

    if (p >= last) {
        goto truncated;
    }

    if (snap->status == NGX_HC_SNAP_NO_TIMERS) {
        p = ngx_slprintf(p, last, "%s", ngx_hc_no_timers);
        goto done;
    }

    if (snap->workers != NULL && snap->nworkers > 0 && p < last) {
        p = ngx_slprintf(p, last, "  ");
        for (w = 0; w < snap->nworkers; w++) {
            const char  *tag;

            if (snap->workers[w].reconciling) {
                tag = "[r]";
            } else if (snap->workers[w].probing) {
                tag = "[p]";
            } else {
                tag = "";
            }

            if (w == 0) {
                p = ngx_slprintf(p, last, "w%ui:%A/%A%s",
                                 w, snap->workers[w].checks,
                                 snap->workers[w].walks, tag);
            } else {
                p = ngx_slprintf(p, last, " w%ui:%A/%A%s",
                                 w, snap->workers[w].checks,
                                 snap->workers[w].walks, tag);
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
        goto truncated;
    }

    for (i = 0; i < snap->npeers; i++) {
        ngx_str_t  up;

        sp = &snap->peers[i];
        up = sp->upstream;
        if (up.data == NULL) {
            up.len = 0;
        }

        if (sp->owner != NGX_INVALID_PID) {
            p = ngx_slprintf(p, last,
                             "  %*s up=%V hc=%ui checking(%P) down=%A refs=%A "
                             "int=%M jit=%M f=%ui/%ui p=%ui/%ui",
                             (int) sp->addr_len, sp->addr,
                             &up, sp->hc_id, sp->owner, sp->down, sp->refs,
                             sp->interval, sp->jitter,
                             sp->fall_count, sp->fails,
                             sp->rise_count, sp->passes);
        } else {
            p = ngx_slprintf(p, last,
                             "  %*s up=%V hc=%ui free down=%A refs=%A "
                             "int=%M jit=%M f=%ui/%ui p=%ui/%ui",
                             (int) sp->addr_len, sp->addr,
                             &up, sp->hc_id, sp->down, sp->refs,
                             sp->interval, sp->jitter,
                             sp->fall_count, sp->fails,
                             sp->rise_count, sp->passes);
        }

        if (sp->last_rt == NGX_HC_RT_NONE) {
            p = ngx_slprintf(p, last, " rt=-\n");
        } else {
            p = ngx_slprintf(p, last, " rt=%M\n", sp->last_rt);
        }

        if (p >= last) {
            goto truncated;
        }
    }

    if (snap->npeers == 0 && p < last) {
        p = ngx_slprintf(p, last, "  (none)\n");
    }

    if (snap->peers_omitted && p < last) {
        p = ngx_slprintf(p, last, "\n... truncated\n");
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

static u_char *
ngx_hc_prom_esc(u_char *p, u_char *last, const u_char *data, size_t len)
{
    size_t  i;

    if (data == NULL) {
        return p;
    }

    for (i = 0; i < len && p < last; i++) {
        u_char  c = data[i];

        if (c == '\\' || c == '"' || c == '\n') {
            if (p + 2 > last) {
                break;
            }
            *p++ = '\\';
            *p++ = (c == '\n') ? 'n' : c;
        } else {
            *p++ = c;
        }
    }

    return p;
}

static u_char *
ngx_hc_prom_pair(u_char *p, u_char *last, const char *key,
                 const u_char *val, size_t val_len, ngx_uint_t first)
{
    if (!first) {
        p = ngx_slprintf(p, last, ",");
    }
    p = ngx_slprintf(p, last, "%s=\"", key);
    p = ngx_hc_prom_esc(p, last, val, val_len);
    p = ngx_slprintf(p, last, "\"");
    return p;
}

static u_char *
ngx_hc_prom_peer_labels(u_char *p, u_char *last, ngx_hc_shm_snapshot_t *snap,
                        ngx_hc_snap_peer_t *sp)
{
    u_char  idbuf[NGX_INT64_LEN];
    size_t  idlen;

    p = ngx_slprintf(p, last, "{");
    p = ngx_hc_prom_pair(p, last, "zone",
                         snap->zone_name.data, snap->zone_name.len, 1);
    p = ngx_hc_prom_pair(p, last, "upstream",
                         sp->upstream.data, sp->upstream.len, 0);
    p = ngx_hc_prom_pair(p, last, "peer",
                         sp->addr, sp->addr_len, 0);
    idlen = ngx_sprintf(idbuf, "%ui", sp->hc_id) - idbuf;
    p = ngx_hc_prom_pair(p, last, "hc_id", idbuf, idlen, 0);
    p = ngx_slprintf(p, last, "}");
    return p;
}

static u_char *
ngx_hc_prom_gauge_n(u_char *p, u_char *last, const char *help,
                    const char *name, ngx_hc_shm_snapshot_t *snap,
                    ngx_atomic_int_t v)
{
    p = ngx_slprintf(p, last,
                     "# HELP %s %s\n"
                     "# TYPE %s gauge\n"
                     "%s{",
                     name, help, name, name);
    p = ngx_hc_prom_pair(p, last, "zone",
                         snap->zone_name.data, snap->zone_name.len, 1);
    p = ngx_slprintf(p, last, "} %A\n", v);
    return p;
}

static u_char *
ngx_hc_prom_gauge_uz(u_char *p, u_char *last, const char *help,
                     const char *name, ngx_hc_shm_snapshot_t *snap,
                     size_t v)
{
    p = ngx_slprintf(p, last,
                     "# HELP %s %s\n"
                     "# TYPE %s gauge\n"
                     "%s{",
                     name, help, name, name);
    p = ngx_hc_prom_pair(p, last, "zone",
                         snap->zone_name.data, snap->zone_name.len, 1);
    p = ngx_slprintf(p, last, "} %uz\n", v);
    return p;
}

static u_char *
ngx_hc_prom_gauge_ui(u_char *p, u_char *last, const char *help,
                     const char *name, ngx_hc_shm_snapshot_t *snap,
                     ngx_uint_t v)
{
    p = ngx_slprintf(p, last,
                     "# HELP %s %s\n"
                     "# TYPE %s gauge\n"
                     "%s{",
                     name, help, name, name);
    p = ngx_hc_prom_pair(p, last, "zone",
                         snap->zone_name.data, snap->zone_name.len, 1);
    p = ngx_slprintf(p, last, "} %ui\n", v);
    return p;
}

static size_t
ngx_hc_format_prom(ngx_hc_shm_snapshot_t *snap, u_char *buf, size_t size)
{
    u_char              *p, *last, *save;
    ngx_uint_t           w, i, omitted;
    ngx_hc_snap_peer_t  *sp;
    ngx_uint_t           truncated;

    if (buf == NULL || size == 0 || snap == NULL
        || snap->status != NGX_HC_SNAP_OK)
    {
        return 0;
    }

    p = buf;
    last = buf + size;
    omitted = snap->peers_omitted;
    truncated = 0;

    p = ngx_hc_prom_gauge_uz(p, last,
            "Shared zone size in bytes",
            "nginx_healthcheck_shm_size_bytes", snap, snap->size);
    p = ngx_hc_prom_gauge_uz(p, last,
            "Estimated used bytes",
            "nginx_healthcheck_shm_used_bytes", snap, snap->used);
    p = ngx_hc_prom_gauge_uz(p, last,
            "Estimated free bytes",
            "nginx_healthcheck_shm_free_bytes", snap, snap->free_est);
    p = ngx_hc_prom_gauge_n(p, last,
            "Number of peer objects in the zone",
            "nginx_healthcheck_peers", snap, snap->peer_count);
    p = ngx_hc_prom_gauge_uz(p, last,
            "Estimated peer capacity",
            "nginx_healthcheck_peers_capacity", snap, snap->max_peers);
    p = ngx_hc_prom_gauge_ui(p, last,
            "Hash bucket count",
            "nginx_healthcheck_hash_buckets", snap, snap->buckets);
    p = ngx_hc_prom_gauge_n(p, last,
            "Reconcile generation",
            "nginx_healthcheck_generation", snap, snap->generation);
    p = ngx_hc_prom_gauge_ui(p, last,
            "Reload generation",
            "nginx_healthcheck_shm_generation", snap, snap->shm_generation);
    p = ngx_hc_prom_gauge_ui(p, last,
            "Worker slot count",
            "nginx_healthcheck_workers", snap, snap->nworkers);

    if (p >= last) {
        return 0;
    }

    if (snap->workers != NULL && snap->nworkers > 0) {
        p = ngx_slprintf(p, last,
                         "# HELP nginx_healthcheck_worker_checks_total "
                         "Probes started by the worker\n"
                         "# TYPE nginx_healthcheck_worker_checks_total counter\n");
        for (w = 0; w < snap->nworkers; w++) {
            p = ngx_slprintf(p, last,
                             "nginx_healthcheck_worker_checks_total{");
            p = ngx_hc_prom_pair(p, last, "zone",
                                 snap->zone_name.data, snap->zone_name.len, 1);
            p = ngx_slprintf(p, last, ",worker=\"%ui\"} %A\n",
                             w, snap->workers[w].checks);
        }

        p = ngx_slprintf(p, last,
                         "# HELP nginx_healthcheck_worker_walks_total "
                         "Reconcile walks performed by the worker\n"
                         "# TYPE nginx_healthcheck_worker_walks_total counter\n");
        for (w = 0; w < snap->nworkers; w++) {
            p = ngx_slprintf(p, last,
                             "nginx_healthcheck_worker_walks_total{");
            p = ngx_hc_prom_pair(p, last, "zone",
                                 snap->zone_name.data, snap->zone_name.len, 1);
            p = ngx_slprintf(p, last, ",worker=\"%ui\"} %A\n",
                             w, snap->workers[w].walks);
        }

        p = ngx_slprintf(p, last,
                         "# HELP nginx_healthcheck_worker_probing "
                         "1 if the worker currently owns a probe\n"
                         "# TYPE nginx_healthcheck_worker_probing gauge\n");
        for (w = 0; w < snap->nworkers; w++) {
            p = ngx_slprintf(p, last,
                             "nginx_healthcheck_worker_probing{");
            p = ngx_hc_prom_pair(p, last, "zone",
                                 snap->zone_name.data, snap->zone_name.len, 1);
            p = ngx_slprintf(p, last, ",worker=\"%ui\"} %ui\n",
                             w, (ngx_uint_t) snap->workers[w].probing);
        }

        p = ngx_slprintf(p, last,
                         "# HELP nginx_healthcheck_worker_reconciling "
                         "1 if the worker holds the reconcile claim\n"
                         "# TYPE nginx_healthcheck_worker_reconciling gauge\n");
        for (w = 0; w < snap->nworkers; w++) {
            p = ngx_slprintf(p, last,
                             "nginx_healthcheck_worker_reconciling{");
            p = ngx_hc_prom_pair(p, last, "zone",
                                 snap->zone_name.data, snap->zone_name.len, 1);
            p = ngx_slprintf(p, last, ",worker=\"%ui\"} %ui\n",
                             w, (ngx_uint_t) snap->workers[w].reconciling);
        }

        p = ngx_slprintf(p, last,
                         "# HELP nginx_healthcheck_worker_pid "
                         "Worker process id, 0 if unset\n"
                         "# TYPE nginx_healthcheck_worker_pid gauge\n");
        for (w = 0; w < snap->nworkers; w++) {
            p = ngx_slprintf(p, last,
                             "nginx_healthcheck_worker_pid{");
            p = ngx_hc_prom_pair(p, last, "zone",
                                 snap->zone_name.data, snap->zone_name.len, 1);
            p = ngx_slprintf(p, last, ",worker=\"%ui\"} %P\n",
                             w, snap->workers[w].pid);
        }
    }

    if (p >= last) {
        return 0;
    }

    /* Peer series: emit HELP/TYPE once, drop remaining peers if the
     * buffer runs out so the file stays valid Prometheus text. */

#define NGX_HC_PROM_PEER_METRIC(help, name, field, spec)                      \
    do {                                                                      \
        p = ngx_slprintf(p, last,                                             \
                         "# HELP " name " " help "\n"                         \
                         "# TYPE " name " gauge\n");                          \
        for (i = 0; i < snap->npeers; i++) {                                  \
            save = p;                                                         \
            sp = &snap->peers[i];                                             \
            p = ngx_slprintf(p, last, name);                                  \
            p = ngx_hc_prom_peer_labels(p, last, snap, sp);                   \
            p = ngx_slprintf(p, last, " " spec "\n", (field));                \
            if (p >= last) {                                                  \
                p = save;                                                     \
                omitted += snap->npeers - i;                                  \
                truncated = 1;                                                \
                goto peers_done;                                              \
            }                                                                 \
        }                                                                     \
    } while (0)

    NGX_HC_PROM_PEER_METRIC(
        "1 if the check object is down",
        "nginx_healthcheck_peer_down",
        sp->down, "%A");
    NGX_HC_PROM_PEER_METRIC(
        "1 if a worker currently owns the probe",
        "nginx_healthcheck_peer_checking",
        (ngx_uint_t) (sp->owner != NGX_INVALID_PID), "%ui");
    NGX_HC_PROM_PEER_METRIC(
        "Probe owner pid, 0 if free",
        "nginx_healthcheck_peer_owner_pid",
        (sp->owner != NGX_INVALID_PID) ? sp->owner : (ngx_pid_t) 0, "%P");
    NGX_HC_PROM_PEER_METRIC(
        "Strong reference count",
        "nginx_healthcheck_peer_refs",
        sp->refs, "%A");
    NGX_HC_PROM_PEER_METRIC(
        "Health check interval",
        "nginx_healthcheck_peer_interval_milliseconds",
        sp->interval, "%M");
    NGX_HC_PROM_PEER_METRIC(
        "Health check jitter",
        "nginx_healthcheck_peer_jitter_milliseconds",
        sp->jitter, "%M");
    NGX_HC_PROM_PEER_METRIC(
        "Consecutive failed probes",
        "nginx_healthcheck_peer_fall",
        sp->fall_count, "%ui");
    NGX_HC_PROM_PEER_METRIC(
        "Fail threshold",
        "nginx_healthcheck_peer_fails",
        sp->fails, "%ui");
    NGX_HC_PROM_PEER_METRIC(
        "Consecutive successful probes",
        "nginx_healthcheck_peer_rise",
        sp->rise_count, "%ui");
    NGX_HC_PROM_PEER_METRIC(
        "Pass threshold",
        "nginx_healthcheck_peer_passes",
        sp->passes, "%ui");

    p = ngx_slprintf(p, last,
                     "# HELP nginx_healthcheck_peer_rt_milliseconds "
                     "Milliseconds from request generation to response "
                     "completion on the last finished probe\n"
                     "# TYPE nginx_healthcheck_peer_rt_milliseconds gauge\n");
    for (i = 0; i < snap->npeers; i++) {
        save = p;
        sp = &snap->peers[i];
        if (sp->last_rt == NGX_HC_RT_NONE) {
            continue;
        }
        p = ngx_slprintf(p, last, "nginx_healthcheck_peer_rt_milliseconds");
        p = ngx_hc_prom_peer_labels(p, last, snap, sp);
        p = ngx_slprintf(p, last, " %M\n", sp->last_rt);
        if (p >= last) {
            p = save;
            omitted += snap->npeers - i;
            truncated = 1;
            goto peers_done;
        }
    }

#undef NGX_HC_PROM_PEER_METRIC

peers_done:

    if (omitted) {
        truncated = 1;
    }

    save = p;
    p = ngx_slprintf(p, last,
                     "# HELP nginx_healthcheck_report_truncated "
                     "1 if some peer series were omitted\n"
                     "# TYPE nginx_healthcheck_report_truncated gauge\n"
                     "nginx_healthcheck_report_truncated{");
    p = ngx_hc_prom_pair(p, last, "zone",
                         snap->zone_name.data, snap->zone_name.len, 1);
    p = ngx_slprintf(p, last, "} %ui\n", (ngx_uint_t) truncated);

    p = ngx_slprintf(p, last,
                     "# HELP nginx_healthcheck_report_peers_omitted "
                     "Peer objects omitted from this scrape\n"
                     "# TYPE nginx_healthcheck_report_peers_omitted gauge\n"
                     "nginx_healthcheck_report_peers_omitted{");
    p = ngx_hc_prom_pair(p, last, "zone",
                         snap->zone_name.data, snap->zone_name.len, 1);
    p = ngx_slprintf(p, last, "} %ui\n", omitted);

    if (p >= last) {
        p = save;
        /* header already complete; drop the trailing gauges rather than
         * emit a truncated line */
    }

    if (size > 0) {
        if (p >= last) {
            p = last - 1;
        }
        *p = '\0';
    }

    return (size_t) (p - buf);
}

static size_t
ngx_hc_report_prom_bufsize(ngx_hc_shm_snapshot_t *snap)
{
    size_t  n;

    n = 8192 + (size_t) snap->npeers * NGX_HC_REPORT_PROM_PEER
      + (size_t) snap->nworkers * 256;

    if (n < NGX_HC_REPORT_PROM_MIN) {
        n = NGX_HC_REPORT_PROM_MIN;
    }
    if (n > NGX_HC_REPORT_PROM_MAX) {
        n = NGX_HC_REPORT_PROM_MAX;
    }
    return n;
}

static ngx_int_t
ngx_hc_http_report_status(ngx_hc_shm_snapshot_t *snap, ngx_uint_t fmt)
{
    if (snap == NULL) {
        return NGX_HTTP_INTERNAL_SERVER_ERROR;
    }

    switch (snap->status) {
    case NGX_HC_SNAP_OK:
        return NGX_HTTP_OK;

    case NGX_HC_SNAP_NO_ZONE:
        return NGX_HTTP_NOT_FOUND;

    case NGX_HC_SNAP_NOT_INIT:
        /* Prom must not emit a partial exposition.  Text keeps the
         * diagnostic line. */
        return (fmt == NGX_HC_REPORT_PROM)
               ? NGX_HTTP_NOT_FOUND
               : NGX_HTTP_OK;

    case NGX_HC_SNAP_BAD_HASH:
    case NGX_HC_SNAP_NO_TIMERS:
        return (fmt == NGX_HC_REPORT_PROM)
               ? NGX_HTTP_INTERNAL_SERVER_ERROR
               : NGX_HTTP_OK;

    default:
        return NGX_HTTP_INTERNAL_SERVER_ERROR;
    }
}

ngx_int_t
ngx_http_shm_report(ngx_http_request_t *r)
{
    ngx_int_t                     rc, status;
    ngx_buf_t                    *b;
    ngx_chain_t                   out;
    ngx_healthcheck_http_main_t  *hmc;
    ngx_healthcheck_http_loc_t   *lc;
    ngx_hc_shm_snapshot_t        *snap;
    ngx_shm_zone_t               *zone;
    ngx_uint_t                    fmt;
    size_t                        len, bufsize;

    if (r->method != NGX_HTTP_GET && r->method != NGX_HTTP_HEAD) {
        return NGX_HTTP_NOT_ALLOWED;
    }

    rc = ngx_http_discard_request_body(r);
    if (rc != NGX_OK) {
        return rc;
    }

    hmc = ngx_http_get_module_main_conf(r, ngx_http_healthcheck_module);
    lc = ngx_http_get_module_loc_conf(r, ngx_http_healthcheck_module);

    fmt = NGX_HC_REPORT_TEXT;
    if (lc != NULL && lc->report_fmt != NGX_CONF_UNSET_UINT) {
        fmt = lc->report_fmt;
    }

    zone = (hmc != NULL) ? hmc->shm : NULL;
    snap = ngx_hc_shm_snapshot(r->pool, zone, ngx_http_generation);
    if (snap == NULL) {
        return NGX_HTTP_INTERNAL_SERVER_ERROR;
    }

    status = ngx_hc_http_report_status(snap, fmt);
    if (status != NGX_HTTP_OK) {
        return status;
    }

    if (fmt == NGX_HC_REPORT_PROM) {
        bufsize = ngx_hc_report_prom_bufsize(snap);
    } else {
        bufsize = NGX_HC_REPORT_TEXT_BUF;
    }

    b = ngx_create_temp_buf(r->pool, bufsize);
    if (b == NULL) {
        return NGX_HTTP_INTERNAL_SERVER_ERROR;
    }

    if (fmt == NGX_HC_REPORT_PROM) {
        len = ngx_hc_format_prom(snap, b->pos, bufsize);
        if (len == 0) {
            return NGX_HTTP_INTERNAL_SERVER_ERROR;
        }
        ngx_str_set(&r->headers_out.content_type,
                    "text/plain; version=0.0.4; charset=utf-8");
        r->headers_out.content_type_len = r->headers_out.content_type.len;
    } else {
        len = ngx_hc_format_text(snap, b->pos, bufsize);
        ngx_str_set(&r->headers_out.content_type, "text/plain");
        r->headers_out.content_type_len = sizeof("text/plain") - 1;
    }

    r->headers_out.content_type_lowcase = NULL;

    b->last = b->pos + len;
    b->last_buf = (r == r->main) ? 1 : 0;
    b->last_in_chain = 1;

    r->headers_out.status = NGX_HTTP_OK;
    r->headers_out.content_length_n = (off_t) len;

    rc = ngx_http_send_header(r);
    if (rc == NGX_ERROR || rc > NGX_OK || r->header_only) {
        return rc;
    }

    out.buf = b;
    out.next = NULL;

    return ngx_http_output_filter(r, &out);
}

void
ngx_stream_shm_report(ngx_stream_session_t *s)
{
    ngx_connection_t               *c;
    ngx_buf_t                      *b;
    ngx_chain_t                     out;
    ngx_healthcheck_stream_main_t  *hmc;
    ngx_healthcheck_stream_srv_t   *sc;
    ngx_hc_shm_snapshot_t          *snap;
    ngx_shm_zone_t                 *zone;
    ngx_uint_t                      fmt;
    size_t                          len, bufsize;

    c = s->connection;

    hmc = ngx_stream_get_module_main_conf(s, ngx_stream_healthcheck_module);
    sc = ngx_stream_get_module_srv_conf(s, ngx_stream_healthcheck_module);

    fmt = NGX_HC_REPORT_TEXT;
    if (sc != NULL && sc->report_fmt != NGX_CONF_UNSET_UINT) {
        fmt = sc->report_fmt;
    }

    zone = (hmc != NULL) ? hmc->shm : NULL;
    snap = ngx_hc_shm_snapshot(c->pool, zone, ngx_stream_generation);
    if (snap == NULL) {
        ngx_stream_finalize_session(s, NGX_STREAM_INTERNAL_SERVER_ERROR);
        return;
    }

    /* Stream has no HTTP status: always write a body.  Prom on a broken
     * zone falls back to the text diagnostic so the client is not given
     * a truncated exposition. */
    if (fmt == NGX_HC_REPORT_PROM && snap->status != NGX_HC_SNAP_OK) {
        fmt = NGX_HC_REPORT_TEXT;
    }

    if (fmt == NGX_HC_REPORT_PROM) {
        bufsize = ngx_hc_report_prom_bufsize(snap);
    } else {
        bufsize = NGX_HC_REPORT_TEXT_BUF;
    }

    b = ngx_create_temp_buf(c->pool, bufsize);
    if (b == NULL) {
        ngx_stream_finalize_session(s, NGX_STREAM_INTERNAL_SERVER_ERROR);
        return;
    }

    if (fmt == NGX_HC_REPORT_PROM) {
        len = ngx_hc_format_prom(snap, b->pos, bufsize);
        if (len == 0) {
            ngx_stream_finalize_session(s, NGX_STREAM_INTERNAL_SERVER_ERROR);
            return;
        }
    } else {
        len = ngx_hc_format_text(snap, b->pos, bufsize);
    }

    b->last = b->pos + len;
    b->last_buf = 1;
    b->flush = 1;

    out.buf = b;
    out.next = NULL;

    if (ngx_stream_top_filter(s, &out, 1) == NGX_ERROR) {
        ngx_stream_finalize_session(s, NGX_STREAM_INTERNAL_SERVER_ERROR);
        return;
    }

    ngx_stream_finalize_session(s, NGX_OK);
}
