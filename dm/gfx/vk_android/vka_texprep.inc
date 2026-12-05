// PEANUTS(plus): the texture-preparation thread (DM_VK_TEX_PREP, live, default 0; a profile turns it on through vk_tune). Included by vka_tex.c, whose table lock
// (g_tmu), serial map, live list and upload paths it uses.
//
// A texture's image is made, and its first content uploaded, where the replay first meets it (vka_tex_get from a draw's binding). When a game streams textures in,
// that is tens to hundreds of new images in one frame, all on the replay thread: Mario Kart World's free roam has frames of 7-260 new images costing 15-58 ms of the
// replay (0.1-0.4 ms each: protection, content, deswizzle and copy), its last frames over 50 ms after the pager and cache fixes (games/MKW "Remaining hitches").
// The game registers a texture ID (treg) before any draw samples it, on its own thread and ahead of the replay. This thread takes those registrations, in order:
//   1. Under g_tmu: the ID still names that serial, no image of it exists, no live image lies over its storage (where the replay would share one or take a level of
//      one), its pool is the one registered, and its content would be tracked (storage_mode ST_TRACK) for a sample: block-compressed or packaged textures only, not
//      linear, sparse, image, compressible or display ones (those keep the replay's path). The pending GPU writes over its storage are applied to a copy of it, as the
//      replay's first upload does (gw_content), and the serial is claimed with the newest write sequence that copy includes (vka_texprep.h).
//   2. Without the lock (holding nvn_pool_use, so the pool is not finalized under the read): the dirty stamp, then the pages protected, then the image made and its
//      storage deswizzled into this thread's own staging (vka_scratch class 2) with the copies recorded into its own command buffer.
//   3. The batch to the queue under V.qmu (vka_prep_submit), ending with a full barrier.
//   4. Under g_tmu again, each image is published (live, in the serial map, counted in the cache's bytes) only when nothing spoiled it meanwhile (prq_verdict): the
//      replay made the serial itself (it never waits for this thread: it marks the claim and goes on), a GPU write its copy lacks was recorded or dropped as done, the
//      CPU wrote its pages since the stamp (the replay's next scan would not see a write that came before a scan that ran while the image was not live yet), its pool
//      changed, or another image appeared over its storage. Discarded images are destroyed once the batch is done on the GPU.
// The replay then finds a made image in the serial map and uses it as is: every submission that can name it is handed to the queue after the batch (queue order),
// whose barrier makes the copies visible to it. Its later CPU writes are found by the replay's dirty scan as for any tracked image; later GPU writes over it by the
// prepare's write list (its gw_seen). An image the thread did not get to in time is made by the replay as before.
static prq_ring g_prq; static prq_set g_prs;   // (under g_tmu)
static pthread_cond_t g_prcv = PTHREAD_COND_INITIALIZER;
static int g_pr_up;   // the thread: 0 not started, 1 running, -1 could not start (under g_tmu)
enum { PS_REREG, PS_MADE, PS_DEAD, PS_FMT, PS_KIND, PS_SPARSE, PS_VIDEO, PS_SOFT, PS_SHARE, PS_MODE, PS_EMPTY, PS_FULL, PS_NOCB, PS_BUDGET, PS_N };
static const char *const ps_why[PS_N] = {"registered again", "image made", "pool gone", "format", "not an asset (DM_VK_TEX_PREP=2 takes them)", "sparse", "video", "soft", "storage shared", "not tracked", "empty",
                                         "claims full", "no batch", "unused budget"};
// Images published and not used by the replay yet (im->prep 1), in bytes: past DM_VK_TEX_PREP_UNUSED_MB (live, default 384) no more are made. A game registers
// textures it may never draw (Mario Kart World: two of three published in a drive were not drawn within the run), and each one is memory the image cache must evict again
static uint64_t g_prep_unused;   // (under g_tmu)
static struct { uint64_t fed, skip[PS_N], made, pv[PV_N], hit, lost, evicted, made_ns, bytes, batches, lock_ns, nimg_at; } PS;   // (under g_tmu)
static int prep_on(void) { return VKA_ENV("DM_VK_TEX_PREP", 0) != 0 && !vka_nan_on(); }
static void *prep_main(void *arg);
// treg: a registration of a texture with no image yet (caller holds g_tmu)
static void prep_feed_locked(int id, const treg_ent *e) {
    if (e->img || !e->t.serial || !e->t.mem || !e->t.pool || g_pr_up < 0 || !vka_ok() || !prep_on()) return;
    if (map_get(e->t.serial)) return;
    if (!g_pr_up) {
        pthread_t th; pthread_attr_t a; pthread_attr_init(&a); pthread_attr_setstacksize(&a, 1 << 20);
        g_pr_up = pthread_create(&th, &a, prep_main, NULL) ? -1 : 1;
        pthread_attr_destroy(&a);
        if (g_pr_up < 0) { VRED("texture preparation: the thread did not start: the replay makes every texture"); return; }
        pthread_detach(th);
    }
    prq_push(&g_prq, id, e->t.serial); PS.fed++;
    pthread_cond_signal(&g_prcv);
}
// The replay is about to make serial's image itself (caller holds g_tmu)
static void prep_replay_makes_locked(uint64_t serial) { if (g_prs.n && prq_cancel(&g_prs, serial)) PS.lost++; }
// A live image starts at t's storage, or at the storage of a texture whose level t's storage is (level_child): the replay would share it (caller holds g_tmu)
static int prep_live_over(const tex_t *t) {
    int k; if (live_first(t->mem, &k)) return 1;
    for (unsigned j = 1; j <= 4; j++) { uint64_t off = nvn_tex_parent_off(&t->d, j); if (off && off <= (uintptr_t)t->mem && live_first(t->mem - off, &k)) return 1; }
    return 0;
}
static int prep_gw_pending(const tex_t *t, uint64_t seen) {   // a GPU write past seen over t's storage is in the list (caller holds g_tmu)
    uint64_t a = (uint64_t)(uintptr_t)t->mem, b = a + t->L.size;
    for (int i = 0; i < g_ngw; i++) if (g_gw[i].seq > seen && g_gw[i].lo < b && a < g_gw[i].hi) return 1;
    return 0;
}
// The kinds this thread makes: sampled content from the storage that the GPU cannot have written (block-compressed) or that came packaged (BNTX layout)
static int prep_kind_ok(const tex_t *t, const vka_fmt *f) {
    const nvn_texdesc *d = &t->d;
    if (d->samples > 1 || f->kind >= 3) return 0;
    if (d->target != NVN_TEXTURE_TARGET_2D && d->target != NVN_TEXTURE_TARGET_2D_ARRAY && d->target != NVN_TEXTURE_TARGET_CUBEMAP && d->target != NVN_TEXTURE_TARGET_CUBEMAP_ARRAY) return 0;
    if (d->flags & (NVN_TEXTURE_FLAGS_IMAGE | NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_SPARSE | NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_DISPLAY)) return 0;
    // DM_VK_TEX_PREP=2: uncompressed ones too (whose content storage_mode tracks for a sample: CPU-written terrain tiles and the like); 1: assets only
    return compressed(f) || t->has_layout || VKA_ENV("DM_VK_TEX_PREP", 0) >= 2;
}
typedef struct { prq_fly *f; vka_img *im; tex_t t; uint64_t pgen; int whole; } pjob;
static uint64_t prep_bytes(const vka_img *im) {   // what upload_ copies for a whole block-linear texture (its levels and layers)
    uint64_t n = 0; const vka_fmt *f = &im->f;
    for (uint32_t lv = 0; lv < im->levels; lv++) { uint32_t w = im->w >> lv ? im->w >> lv : 1, h = im->h >> lv ? im->h >> lv : 1;
        n += (uint64_t)((w + f->bw - 1) / f->bw) * f->bpb * ((h + f->bh - 1) / f->bh) * im->layers; }
    return n;
}
typedef struct { vka_img *im; uint64_t v; } pgrave;
static void *prep_main(void *arg) {
    (void)arg; pthread_setname_np(pthread_self(), "vk-texprep"); vka_fp_host("vk-texprep");
    t_prep = 1;
    enum { NJ = 16 };
    pjob jobs[NJ]; VkCommandBuffer cb = VK_NULL_HANDLE; pgrave *grave = NULL; int ngrave = 0, gcap = 0; uint64_t last_log = now_ns();
    for (;;) {
        pthread_mutex_lock(&g_tmu);
        while (!prq_len(&g_prq)) pthread_cond_wait(&g_prcv, &g_tmu);
        pthread_mutex_unlock(&g_tmu);
        // Staging in flight past DM_VK_TEX_PREP_INFLIGHT_MB (live, default 96): the oldest batch is waited for first
        for (uint64_t old = 0; vka_prep_inflight(&old) > (uint64_t)(VKA_ENVF("DM_VK_TEX_PREP_INFLIGHT_MB", 96.0) * 1048576.0) && old && vka_prep_wait(old);) {}
        if (!cb) cb = vka_prep_begin();
        int nj = 0; uint64_t t0 = now_ns(), staged = 0;
        double budget_ms = VKA_ENVF("DM_VK_TEX_PREP_BATCH_MS", 4.0), budget_mb = VKA_ENVF("DM_VK_TEX_PREP_BATCH_MB", 32.0);
        while (nj < NJ && (now_ns() - t0) / 1e6 < budget_ms && staged / 1048576.0 < budget_mb) {
            nvn_pool_use(1);   // before g_tmu, as the replay takes them; held until the storage is read
            pthread_mutex_lock(&g_tmu);
            prq_req r; if (!prq_pop(&g_prq, &r)) { pthread_mutex_unlock(&g_tmu); nvn_pool_use(0); break; }
            const treg_ent *te = treg_lookup(r.id);
            tex_t t = te->t; uint64_t pgen = te->pgen; vka_fmt f; int why = -1; uint8_t *c = NULL; uint64_t seen = 0; prq_fly *fl = NULL;
            if (te->t.serial != r.serial || te->img) why = PS_REREG;
            else if (map_get(t.serial)) why = PS_MADE;
            else if (pgen && nvn_pool_live(t.pool, NULL, NULL) != pgen) why = PS_DEAD;
            else if (!vka_fmt_of(t.d.format, &f)) why = PS_FMT;
            else if (!prep_kind_ok(&t, &f)) why = PS_KIND;
            else if (pool_sparse(t.pool) || sparse_sampled(&t, &f)) why = PS_SPARSE;
            else if (dm_codec_is_video_mem(t.mem, t.L.size, NULL)) why = PS_VIDEO;
            else if (soft_on() && soft_want(&t, &f, ST_TRACK)) why = PS_SOFT;
            else if (prep_live_over(&t) || prq_has_lo(&g_prs, (uint64_t)(uintptr_t)t.mem)) why = PS_SHARE;
            else if ((double)g_prep_unused > VKA_ENVF("DM_VK_TEX_PREP_UNUSED_MB", 384.0) * 1048576.0) why = PS_BUDGET;
            else if (!cb) why = PS_NOCB;
            else {
                c = gw_content(t.mem, t.L.size, &seen);   // the storage as the GPU will see it after the writes recorded so far (the replay's first upload reads it so)
                if (storage_mode(&t, c ? c : t.mem, &f, vksm_get(&g_cpuw, t.serial) != NULL, 1, 0) != ST_TRACK) why = PS_MODE;
                else if (!(fl = prq_claim(&g_prs, t.serial, (uint64_t)(uintptr_t)t.mem, (uint64_t)(uintptr_t)t.mem + t.L.size, seen))) why = PS_FULL;
            }
            if (why >= 0) { PS.skip[why]++; pthread_mutex_unlock(&g_tmu); nvn_pool_use(0); free(c); continue; }
            pthread_mutex_unlock(&g_tmu);
            uint64_t m0 = now_ns();
            if (!mem_any_mapped(c ? c : t.mem, &t)) {   // nothing in it yet: the game fills it later, and the replay's path tracks it from there
                nvn_pool_use(0); free(c); pthread_mutex_lock(&g_tmu); prq_release(&g_prs, fl); PS.skip[PS_EMPTY]++; pthread_mutex_unlock(&g_tmu); continue; }
            uint64_t stamp = nvn_dirty_now(); const void *span = nvn_dirty_span(t.mem, t.L.size);
            nvn_dirty_protect(t.mem, t.L.size);   // stamp, protect, then read (upload_tracked): a write during the read is seen at the publish or the next scan
            vka_img *im = img_create(&t, &f, 0);
            if (!im) { nvn_pool_use(0); free(c); pthread_mutex_lock(&g_tmu); prq_release(&g_prs, fl); PS.skip[PS_FMT]++; pthread_mutex_unlock(&g_tmu); continue; }
            im->stamp = stamp; im->span = span; im->track = 1; im->mode = ST_TRACK; im->from_mem = 1; im->gw_seen = seen;
            img_edges_take(im);
            vka_img_barrier(cb, im->img, im->aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
            if (!c) c = unmapped_content(&t);
            uint64_t nb = 0; tex_t tc = t; if (c) tc.mem = c;
            upload_(im, &tc, cb, &nb);   // (not upload(): its time and bytes are the replay's, the [longframe] line's "texture uploads")
            nvn_pool_use(0); free(c);
            im->inited = 1; staged += nb;
            jobs[nj++] = (pjob){fl, im, t, pgen, nb == prep_bytes(im)};   // (fewer bytes: no staging, or a piece not deswizzled; not published)
            PS.made_ns += now_ns() - m0;   // (written by this thread only; read for the log line)
        }
        if (!nj) continue;   // (nothing recorded: the batch stays open for the next round)
        uint64_t lk = 0, v = vka_prep_submit(cb, &lk); cb = VK_NULL_HANDLE;
        pthread_mutex_lock(&g_tmu);
        PS.batches++; PS.lock_ns += lk;
        for (int i = 0; i < nj; i++) {
            pjob *j = &jobs[i]; vka_img *im = j->im; const tex_t *t = &j->t;
            int pv = prq_verdict(j->f, v != 0 && j->whole, map_get(t->serial) != NULL, prep_live_over(t), !j->pgen || nvn_pool_live(t->pool, NULL, NULL) == j->pgen,
                                 nvn_dirty_since_span(im->span, im->mem, im->L.size, im->stamp), prep_gw_pending(t, j->f->gw_seen));
            prq_release(&g_prs, j->f); PS.pv[pv]++; PS.made++;
            if (pv != PV_OK) { if (ngrave == gcap) { gcap = gcap ? gcap * 2 : 64; grave = realloc(grave, (size_t)gcap * sizeof *grave); } grave[ngrave++] = (pgrave){im, v}; continue; }
            im->last_frame = vka_frame(); im->last_fence = vka_fence_last(); im->prep = 1; g_prep_unused += im->bytes;
            live_add(im);
            if (atomic_load_explicit(&vka_rb_track, memory_order_relaxed)) rb_created_locked(im);
            big_note(im, t);
            g_img_bytes += im->bytes; g_img_made_n++; g_img_made_b += im->bytes; PS.bytes += im->bytes;
            cpuw_take(t->serial, 0); g_st_up[ST_TRACK]++;
            map_put(t->serial, im);
            vka_memtrim_hint(t->mem, t->L.size);
        }
        uint64_t now = now_ns();
        if (now - last_log > 10000000000ull && PS.fed) {
            last_log = now; char sk[512]; size_t o = 0; sk[0] = 0;
            for (int k = 0; k < PS_N; k++) if (PS.skip[k] && o < sizeof sk) o += (size_t)snprintf(sk + o, sizeof sk - o, "%s%s %llu", o ? ", " : "", ps_why[k], (unsigned long long)PS.skip[k]);
            char dv[512]; o = 0; dv[0] = 0;
            for (int k = 1; k < PV_N; k++) if (PS.pv[k] && o < sizeof dv) o += (size_t)snprintf(dv + o, sizeof dv - o, "%s%s %llu", o ? ", " : "", prq_why[k], (unsigned long long)PS.pv[k]);
            uint64_t nn, nns; vka_tex_new_stats(&nn, &nns);
            VLOG("texture preparation: %llu registrations fed, %llu made (%.2f ms each, %.0f MiB published), %llu published, %llu of them used by the replay, %llu evicted unused (%.0f MiB unused now); the replay made %llu new images itself since the last line (%llu it needed while this thread held them); "
                 "not published: %s; not taken: %s; %llu batches, queue lock %.2f ms each (DM_VK_TEX_PREP)",
                 (unsigned long long)PS.fed, (unsigned long long)PS.made, PS.made ? PS.made_ns / 1e6 / PS.made : 0.0, PS.bytes / 1048576.0, (unsigned long long)PS.pv[PV_OK], (unsigned long long)PS.hit, (unsigned long long)PS.evicted, g_prep_unused / 1048576.0,
                 (unsigned long long)(nn - PS.nimg_at), (unsigned long long)PS.lost, dv[0] ? dv : "none", sk[0] ? sk : "none", (unsigned long long)PS.batches, PS.batches ? PS.lock_ns / 1e6 / PS.batches : 0.0);
            PS.nimg_at = nn;
        }
        pthread_mutex_unlock(&g_tmu);
        // Discarded images: destroyed once their batch is done (never live, never in the map: nothing else holds them)
        int k = 0;
        for (int i = 0; i < ngrave; i++) { if (!grave[i].v || vka_prep_reached(grave[i].v)) img_destroy(grave[i].im); else grave[k++] = grave[i]; }
        ngrave = k;
    }
    return NULL;
}
static void prep_hit_locked(vka_img *im) { im->prep = 2; PS.hit++; g_prep_unused -= im->bytes; }
static void prep_gone_locked(vka_img *im) { if (im->prep == 1) { im->prep = 0; g_prep_unused -= im->bytes; PS.evicted++; } }   // an unused published image freed (evicted)
