#ifndef HGX_HEALTHCHECK_CONF_H
#define HGX_HEALTHCHECK_CONF_H

#include <ngx_core.h>

#define NGX_HEALTHCHECK_CMP_PE  0   /* present     */
#define NGX_HEALTHCHECK_CMP_NP  1   /* not present */
#define NGX_HEALTHCHECK_CMP_EQ  2   /* equal       */
#define NGX_HEALTHCHECK_CMP_NE  3   /* not equal   */
#define NGX_HEALTHCHECK_CMP_LK  4   /* like        */
#define NGX_HEALTHCHECK_CMP_NL  5   /* not like    */


typedef struct ngx_healthcheck_http_hc_s {

} ngx_healthcheck_http_hc_t;

typedef struct ngx_healthcheck_http_loc_s {
    ngx_healthcheck_http_hc_t *health_check;
} ngx_healthcheck_http_loc_t;

typedef struct ngx_healthcheck_http_match_s {
    ngx_str_t   name;
    ngx_array_t stat_codes_min;
    ngx_array_t stat_codes_max;
    ngx_array_t stat_codes_not;
    ngx_array_t head_names;
    ngx_array_t head_vals;
    ngx_array_t head_cmp;
    ngx_array_t body_vals;
    ngx_array_t body_cmp;
    ngx_array_t variables;
} ngx_healthcheck_http_match_t;

typedef struct ngx_healthcheck_http_main_s {
    ngx_array_t matches;
} ngx_healthcheck_http_main_t;

#endif
