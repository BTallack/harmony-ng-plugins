/* Events of the Hub for the Harmony-NG plugins: what happens on the Hub without the plugin, for one
 * that names them in its manifest ("events"). Header only, needs plugin.h. */
#ifndef HNG_EVENTS_H
#define HNG_EVENTS_H

#include "plugin.h"

/* An event (docs/PLUGINS.md of harmony-ng, "Events from the Hub"): 1 and its name, 0 for a command.
 * Ask this before plg_parse(): the data of an event can hold a "command" of another device, so only
 * the datagram's own "event" counts, not one further inside. An event has up to 4095 bytes: the
 * buffer of plg_recv() needs 4096.
 * The fields of the data: a text or number with plg_json_str(buf, ...), a list ("files", "linkedTo")
 * with plg_json_has(). plg_json_str() takes the first match, and the names in the "commands" of a
 * device_state are the user's: do not read what comes after them ("since", "age") with it. */
PLG_FN int plg_event(const char *buf, char *name, size_t name_sz) {
    int depth = 0;
    name[0] = '\0';
    for (const char *p = buf; *p; p++) {
        if (*p == '{' || *p == '[') depth++;
        else if (*p == '}' || *p == ']') depth--;
        else if (*p == '"') {
            const char *key = p++;
            while (*p && *p != '"') p += *p == '\\' && p[1] ? 2 : 1;
            if (!*p) return 0;
            const char *v = p + 1;
            while (*v == ' ') v++;
            if (depth == 1 && *v == ':' && p - key == 6 && strncmp(key, "\"event\"", 7) == 0) {
                for (v++; *v == ' '; v++) {}
                size_t n = *v == '"' ? strcspn(v + 1, "\"") : 0;
                if (n && n < name_sz) {
                    memcpy(name, v + 1, n);
                    name[n] = '\0';
                }
                return 1; /* also with a name this plugin has no room for: not a command */
            }
        }
    }
    return 0;
}

/* 1 when the list "key" has this text: plg_json_has(buf, "files", "devices") in a config_changed,
 * plg_json_has(buf, "linkedTo", <id of the plugin's device>) in an event of a linked device */
PLG_FN int plg_json_has(const char *buf, const char *key, const char *value) {
    char search[72];
    size_t n = strlen(value);
    snprintf(search, sizeof(search), "\"%s\":", key);
    for (const char *p = buf; (p = strstr(p, search)) != NULL;) {
        p += strlen(search);
        while (*p == ' ') p++;
        if (*p != '[') continue; /* a command of that name, not the list */
        for (p++; *p && *p != ']'; p++) {
            if (*p != '"') continue;
            const char *v = ++p;
            while (*p && *p != '"') p += *p == '\\' && p[1] ? 2 : 1;
            if (!*p) return 0;
            if ((size_t)(p - v) == n && memcmp(v, value, n) == 0) return 1;
        }
        return 0;
    }
    return 0;
}

/* 1 when this Hub sends the event (HARMONY_EVENTS), for all devices or for the plugin's own. 0 on
 * older firmware too: the plugin then polls as before. */
PLG_FN int plg_event_on(const char *name) {
    const char *p = getenv("HARMONY_EVENTS");
    size_t n = strlen(name);
    while (p && *p) {
        if (strncmp(p, name, n) == 0 && (p[n] == '\0' || p[n] == ',' || p[n] == ':')) return 1;
        p = strchr(p, ',');
        if (p) p++;
    }
    return 0;
}

#endif /* HNG_EVENTS_H */
