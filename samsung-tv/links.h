/* The volume of an external speaker, as the plugin of that device reports it to the Hub: for a TV that the
 * user linked to its soundbar or receiver (docs/API.md 3.12). The TV does not see a change made on the
 * speaker itself. Part of samsung_tv.c, before state.h.
 *
 * Which devices are linked is in the Hub's device list. Their volume comes with the event device_state, and
 * from GET /api/device-state at the start, after a change of the list and once a minute, because an event is
 * not repeated and can get lost. It is only read: a linked device never gets a command from here. */

typedef struct {
    char id[64], power[12];
    int volume, muted; /* volume 0 to 100; -1: not known */
    uint64_t at;       /* when this was so */
} linked_t;

static linked_t s_linked[24];
static inv_t s_states_of = {.fd = -1}; /* the read of the state of every device */
static uint64_t s_states_at;           /* when it began */

static void state_changed(const char *host, int input);

static int is_linked(const hdev_t *d, const char *id) {
    char quoted[68];
    snprintf(quoted, sizeof(quoted), "\"%s\"", id);
    return id[0] && strstr(d->links, quoted) != NULL;
}

/* Linked to one of our devices, and not one of ours itself: a TV is no speaker of another TV */
static int link_counts(const char *id) {
    int linked = 0;
    for (int i = 0; i < s_ndev; i++) {
        if (strcmp(s_dev[i].id, id) == 0) return 0;
        linked |= is_linked(&s_dev[i], id);
    }
    return linked;
}

static linked_t *linked_of(const char *id) {
    linked_t *slot = NULL;
    for (size_t i = 0; i < sizeof(s_linked) / sizeof(s_linked[0]); i++) {
        linked_t *l = &s_linked[i];
        if (strcmp(l->id, id) == 0) return l;
        if (!slot && !link_counts(l->id)) slot = l; /* free, or not linked any more */
    }
    if (!slot) {
        static int said;
        if (!said) printf("[-] " ID ": too many linked devices, the volume of some is not known\n");
        said = 1;
        return NULL;
    }
    memset(slot, 0, sizeof(*slot));
    snprintf(slot->id, sizeof(slot->id), "%s", id);
    slot->volume = slot->muted = -1;
    return slot;
}

static void linked_set(linked_t *l, const char *power, int volume, int muted) {
    int switched = l->power[0] && strcmp(l->power, power) != 0;
    if (!switched && l->power[0] && l->volume == volume && l->muted == muted) return;
    snprintf(l->power, sizeof(l->power), "%s", power);
    l->volume = volume;
    l->muted = muted;
    for (int i = 0; i < s_ndev; i++) {
        if (!is_linked(&s_dev[i], l->id)) continue;
        if (tv_of(s_dev[i].host)->st.external) s_dirty = 1;
        if (switched) state_changed(s_dev[i].host, 0); /* the TV may select it, or its own speakers: read it soon */
    }
}

/* An entry of the Hub's device state, from the event or the list, as it was at that time */
static void linked_entry(const char *entry, uint64_t at) {
    char id[64], v[24], power[12];
    int volume = -1, muted = -1;
    plg_json_str(entry, "device", id, sizeof(id));
    linked_t *l = link_counts(id) ? linked_of(id) : NULL;
    if (!l || at < l->at) return; /* the list was asked for before the last event */
    plg_json_str(entry, "power", power, sizeof(power));
    if (plg_json_true(entry, "available")) { /* not there in the "removed" form */
        plg_json_str(entry, "volume", v, sizeof(v));
        double n = isdigit((unsigned char)v[0]) ? strtod(v, NULL) : -1;
        if (n >= 0 && n <= 1) volume = (int)(n * 100 + 0.5);
        plg_json_str(entry, "muted", v, sizeof(v));
        muted = strcmp(v, "true") == 0 ? 1 : strcmp(v, "false") == 0 ? 0 : -1;
    }
    l->at = at;
    linked_set(l, power[0] ? power : "unknown", volume, muted);
}

static void linked_event(const char *buf) {
    for (int i = 0; i < s_ndev; i++) {
        if (!plg_json_has(buf, "linkedTo", s_dev[i].id)) continue;
        linked_entry(buf, plg_mono_ms());
        return;
    }
}

/* When the list of states is to be read */
static uint64_t linked_due(void) {
    if (s_states_of.fd >= 0) return UINT64_MAX;
    for (int i = 0; i < s_ndev; i++) if (s_dev[i].links[0]) return s_states_of.next;
    return UINT64_MAX;
}

/* The devices or their links changed. What is not linked any more is forgotten: it would be old when it is
 * linked again. */
static void linked_again(void) {
    for (size_t i = 0; i < sizeof(s_linked) / sizeof(s_linked[0]); i++) {
        if (s_linked[i].id[0] && !link_counts(s_linked[i].id)) memset(&s_linked[i], 0, sizeof(s_linked[i]));
    }
    s_states_of.next = 0; /* also after a read that is under way */
}

static void linked_read(void) {
    s_states_at = plg_mono_ms();
    inv_start(&s_states_of);
    s_states_of.state = 1;
}

static void linked_state(const char *dev, const char *cfg) {
    (void)cfg;
    linked_entry(dev, s_states_at);
}

/* The whole list was read: a device that is not in it has no state */
static void linked_done(void) {
    for (size_t i = 0; i < sizeof(s_linked) / sizeof(s_linked[0]); i++) {
        linked_t *l = &s_linked[i];
        if (l->id[0] && l->at < s_states_at) linked_set(l, "unknown", -1, -1);
    }
}

/* The linked device whose volume is that of the external speaker: the only one that reports a volume and is
 * not off. NULL with none or several, because the TV does not say which one it uses. */
static const linked_t *linked_speaker(const hdev_t *d) {
    static unsigned said; /* one bit for each of our devices */
    const unsigned me = 1u << (d - s_dev);
    const linked_t *one = NULL;
    int n = 0;
    for (size_t i = 0; i < sizeof(s_linked) / sizeof(s_linked[0]); i++) {
        const linked_t *l = &s_linked[i];
        if (l->volume < 0 || strcmp(l->power, "off") == 0 || !is_linked(d, l->id) || !link_counts(l->id)) continue;
        one = l;
        n++;
    }
    if (n < 2) said &= ~me;
    else if (!(said & me)) {
        said |= me;
        printf("[-] " ID ": device %s: %d linked devices report a volume, so the volume is the TV's own and can be old: "
               "link only the soundbar or receiver\n", d->id, n);
    }
    return n == 1 ? one : NULL;
}
