
static void *
ngx_http_healthcheck_create_main_conf(ngx_conf_t *cf)
{
    ngx_healthcheck_main_conf_t  *mcf;

    mcf = ngx_pcalloc(cf->pool, sizeof(ngx_healthcheck_main_conf_t));
    if (mcf == NULL) {
        return NULL;
    }

    mcf->shm_size = 2 * 1024 * 1024;

    return mcf;
}


static ngx_int_t
ngx_http_healthcheck_postconfiguration(ngx_conf_t *cf)
{
    ngx_healthcheck_main_conf_t  *mcf;

    mcf = ngx_http_conf_get_module_main_conf(cf, ngx_http_healthcheck_module);
    if (mcf == NULL) {
        return NGX_OK;
    }

    if (mcf->healthchecks == NULL || mcf->healthchecks->nelts == 0) {
        return NGX_OK;
    }

    mcf->shm_zone = ngx_shared_memory_add(cf, &ngx_http_healthcheck_shm_name,
                                          mcf->shm_size,
                                          &ngx_http_healthcheck_module);
    if (mcf->shm_zone == NULL) {
        return NGX_ERROR;
    }

    mcf->shm_zone->init = ngx_http_healthcheck_init_zone;
    mcf->shm_zone->data = mcf;

    return NGX_OK;
}


static ngx_int_t
ngx_http_healthcheck_init_zone(ngx_shm_zone_t *zone, void *data)
{
    ngx_healthcheck_main_conf_t  *mcf = zone->data;
    ngx_healthcheck_main_conf_t  *omcf = data;
    ngx_healthcheck_shm_t        *shm;
    ngx_healthcheck_http_hc_t    *hcs;
    ngx_http_upstream_srv_conf_t *us;
    ngx_uint_t                    i, j, nchecks, total_peers, capacity;
    ngx_int_t                     rc;

    if (omcf && omcf->shm) {
        zone->data = omcf->shm;
        mcf->shm = omcf->shm;
        return NGX_OK;
    }

    shm = (ngx_healthcheck_shm_t *) zone->shm.addr;
    shm->shpool = (ngx_slab_pool_t *) zone->shm.addr;

    if (ngx_shmtx_create(&shm->mutex, &shm->lock,
                         (u_char *) "healthcheck_peers") != NGX_OK)
    {
        return NGX_ERROR;
    }

    ngx_rbtree_init(&shm->tree, &shm->sentinel,
                    ngx_healthcheck_rbtree_insert_value);

    total_peers = 0;
    hcs = mcf->healthchecks->elts;

    for (i = 0; i < mcf->healthchecks->nelts; i++) {
        us = hcs[i].upstream;
        if (us == NULL || us->peer.data == NULL) {
            continue;
        }

        for (j = 0; j < i; j++) {
            if (hcs[j].upstream == us) {
                break;
            }
        }
        if (j < i) {
            continue;
        }

        {
            ngx_http_upstream_rr_peers_t  *peers = us->peer.data;

            total_peers += peers->number;
            if (peers->next) {
                total_peers += peers->next->number;
            }
        }
    }

    capacity = total_peers + total_peers / 2 + 16;
    if (capacity < 32) {
        capacity = 32;
    }

    shm->capacity = capacity;
    shm->nused = 0;

    shm->peers = ngx_slab_calloc(shm->shpool,
                     sizeof(ngx_healthcheck_peer_slot_t) * capacity);
    if (shm->peers == NULL) {
        return NGX_ERROR;
    }

    for (i = 0; i < mcf->healthchecks->nelts; i++) {
        us = hcs[i].upstream;
        if (us == NULL || us->peer.data == NULL) {
            continue;
        }

        for (j = 0; j < i; j++) {
            if (hcs[j].upstream == us) {
                break;
            }
        }
        if (j < i) {
            continue;
        }

        nchecks = ngx_healthcheck_count_checks_for_upstream(mcf->healthchecks,
                                                            us);
        if (nchecks == 0) {
            nchecks = 1;
        }

        rc = ngx_healthcheck_fill_from_upstream(shm, us, nchecks, zone->shm.log);
        if (rc != NGX_OK) {
            return NGX_ERROR;
        }
    }

    zone->data = shm;
    mcf->shm = shm;

    ngx_log_error(NGX_LOG_NOTICE, zone->shm.log, 0,
                  "healthcheck: shm ready, peers=%ui capacity=%ui",
                  shm->nused, shm->capacity);

    return NGX_OK;
}


static ngx_uint_t
ngx_healthcheck_count_checks_for_upstream(ngx_array_t *healthchecks,
    ngx_http_upstream_srv_conf_t *us)
{
    ngx_healthcheck_http_hc_t  *hcs;
    ngx_uint_t                  i, n;

    hcs = healthchecks->elts;
    n = 0;

    for (i = 0; i < healthchecks->nelts; i++) {
        if (hcs[i].upstream == us) {
            n++;
        }
    }

    return n;
}


static ngx_int_t
ngx_healthcheck_fill_from_upstream(ngx_healthcheck_shm_t *shm,
    ngx_http_upstream_srv_conf_t *us, ngx_uint_t nchecks, ngx_log_t *log)
{
    ngx_http_upstream_rr_peers_t  *peers, *backup;
    ngx_http_upstream_rr_peer_t   *peer;
    ngx_healthcheck_peer_slot_t   *slot, *found;
    ngx_healthcheck_peer_check_t  *checks;
    u_char                        *p;
    ngx_uint_t                     k;

    peers = us->peer.data;
    if (peers == NULL) {
        return NGX_OK;
    }

    ngx_http_upstream_rr_peers_rlock(peers);

    for (peer = peers->peer; peer; peer = peer->next) {

        found = ngx_healthcheck_rbtree_lookup(shm, peer->sockaddr, peer->socklen);
        if (found) {
            continue;
        }

        if (shm->nused >= shm->capacity) {
            ngx_http_upstream_rr_peers_unlock(peers);
            ngx_log_error(NGX_LOG_EMERG, log, 0,
                          "healthcheck: no free peer slots");
            return NGX_ERROR;
        }

        slot = &shm->peers[shm->nused];
        ngx_memzero(slot, sizeof(*slot));
        slot->used = 1;
        slot->index = shm->nused;
        slot->socklen = peer->socklen;

        slot->sockaddr = ngx_slab_alloc(shm->shpool, peer->socklen);
        if (slot->sockaddr == NULL) {
            ngx_http_upstream_rr_peers_unlock(peers);
            return NGX_ERROR;
        }
        ngx_memcpy(slot->sockaddr, peer->sockaddr, peer->socklen);

        if (peer->name.len) {
            p = ngx_slab_alloc(shm->shpool, peer->name.len);
            if (p == NULL) {
                ngx_http_upstream_rr_peers_unlock(peers);
                return NGX_ERROR;
            }
            ngx_memcpy(p, peer->name.data, peer->name.len);
            slot->name_data = p;
            slot->name.data = p;
            slot->name.len = peer->name.len;
        }

        if (peer->server.len) {
            p = ngx_slab_alloc(shm->shpool, peer->server.len);
            if (p == NULL) {
                ngx_http_upstream_rr_peers_unlock(peers);
                return NGX_ERROR;
            }
            ngx_memcpy(p, peer->server.data, peer->server.len);
            slot->server_data = p;
            slot->server.data = p;
            slot->server.len = peer->server.len;
        }

        slot->nchecks = nchecks;
        checks = ngx_slab_calloc(shm->shpool,
                     sizeof(ngx_healthcheck_peer_check_t) * nchecks);
        if (checks == NULL) {
            ngx_http_upstream_rr_peers_unlock(peers);
            return NGX_ERROR;
        }
        slot->checks = checks;
        slot->down = 0;

        for (k = 0; k < nchecks; k++) {
            checks[k].next_check = ngx_current_msec + (ngx_random() % 3000);
        }

        /* rbtree key = crc32(sockaddr) */
        slot->node.key = ngx_crc32_short((u_char *) peer->sockaddr,
                                         peer->socklen);
        ngx_rbtree_insert(&shm->tree, &slot->node);

        shm->nused++;
    }

    backup = peers->next;
    if (backup) {
        for (peer = backup->peer; peer; peer = peer->next) {

            found = ngx_healthcheck_rbtree_lookup(shm, peer->sockaddr,
                                                  peer->socklen);
            if (found) {
                continue;
            }

            if (shm->nused >= shm->capacity) {
                ngx_http_upstream_rr_peers_unlock(peers);
                ngx_log_error(NGX_LOG_EMERG, log, 0,
                              "healthcheck: no free peer slots (backup)");
                return NGX_ERROR;
            }

            slot = &shm->peers[shm->nused];
            ngx_memzero(slot, sizeof(*slot));
            slot->used = 1;
            slot->index = shm->nused;
            slot->socklen = peer->socklen;

            slot->sockaddr = ngx_slab_alloc(shm->shpool, peer->socklen);
            if (slot->sockaddr == NULL) {
                ngx_http_upstream_rr_peers_unlock(peers);
                return NGX_ERROR;
            }
            ngx_memcpy(slot->sockaddr, peer->sockaddr, peer->socklen);

            if (peer->name.len) {
                p = ngx_slab_alloc(shm->shpool, peer->name.len);
                if (p == NULL) {
                    ngx_http_upstream_rr_peers_unlock(peers);
                    return NGX_ERROR;
                }
                ngx_memcpy(p, peer->name.data, peer->name.len);
                slot->name_data = p;
                slot->name.data = p;
                slot->name.len = peer->name.len;
            }

            if (peer->server.len) {
                p = ngx_slab_alloc(shm->shpool, peer->server.len);
                if (p == NULL) {
                    ngx_http_upstream_rr_peers_unlock(peers);
                    return NGX_ERROR;
                }
                ngx_memcpy(p, peer->server.data, peer->server.len);
                slot->server_data = p;
                slot->server.data = p;
                slot->server.len = peer->server.len;
            }

            slot->nchecks = nchecks;
            checks = ngx_slab_calloc(shm->shpool,
                         sizeof(ngx_healthcheck_peer_check_t) * nchecks);
            if (checks == NULL) {
                ngx_http_upstream_rr_peers_unlock(peers);
                return NGX_ERROR;
            }
            slot->checks = checks;

            for (k = 0; k < nchecks; k++) {
                checks[k].next_check = ngx_current_msec + (ngx_random() % 3000);
            }

            slot->node.key = ngx_crc32_short((u_char *) peer->sockaddr,
                                             peer->socklen);
            ngx_rbtree_insert(&shm->tree, &slot->node);

            shm->nused++;
        }
    }

    ngx_http_upstream_rr_peers_unlock(peers);

    return NGX_OK;
}


static void
ngx_healthcheck_rbtree_insert_value(ngx_rbtree_node_t *temp,
    ngx_rbtree_node_t *node, ngx_rbtree_node_t *sentinel)
{
    ngx_rbtree_node_t           **p;
    ngx_healthcheck_peer_slot_t  *sn, *st;

    for ( ;; ) {

        if (node->key < temp->key) {
            p = &temp->left;
        } else if (node->key > temp->key) {
            p = &temp->right;
        } else {
            sn = (ngx_healthcheck_peer_slot_t *) node;
            st = (ngx_healthcheck_peer_slot_t *) temp;

            p = (ngx_memn2cmp((u_char *) sn->sockaddr, (u_char *) st->sockaddr,
                              sn->socklen, st->socklen) < 0)
                ? &temp->left : &temp->right;
        }

        if (*p == sentinel) {
            break;
        }

        temp = *p;
    }

    *p = node;
    node->parent = temp;
    node->left = sentinel;
    node->right = sentinel;
    ngx_rbt_red(node);
}


static ngx_healthcheck_peer_slot_t *
ngx_healthcheck_rbtree_lookup(ngx_healthcheck_shm_t *shm,
    struct sockaddr *sa, socklen_t socklen)
{
    ngx_rbtree_node_t           *node, *sentinel;
    ngx_healthcheck_peer_slot_t *slot;
    ngx_uint_t                   hash;
    ngx_int_t                    rc;

    node = shm->tree.root;
    sentinel = shm->tree.sentinel;
    hash = ngx_crc32_short((u_char *) sa, socklen);

    while (node != sentinel) {

        if (hash < node->key) {
            node = node->left;
            continue;
        }

        if (hash > node->key) {
            node = node->right;
            continue;
        }

        slot = (ngx_healthcheck_peer_slot_t *) node;

        rc = ngx_memn2cmp((u_char *) sa, (u_char *) slot->sockaddr,
                          socklen, slot->socklen);
        if (rc == 0) {
            return slot;
        }

        node = (rc < 0) ? node->left : node->right;
    }

    return NULL;
}