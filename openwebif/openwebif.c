/* SPDX-License-Identifier: MIT */
#include "plugin.h"

struct key { const char *name, *path; int repeat; };
static const struct key keys[] = {
#include "commands.inc"
    {NULL, NULL, 0}
};

/* A failed command must never be retried automatically (e.g. power toggle). */
static const char *dispatch(const char *buf, const plg_msg_t *m) {
    if (m->is_release || m->stale) return NULL;
    if (strcmp(m->action,"tap") && !m->is_press && !m->is_repeat)
        return "Invalid action";
    const struct key *key = keys;
    while (key->name && strcmp(key->name, m->command)) ++key;
    if (!key->name) return "Unsupported command";
    if (m->is_repeat && !key->repeat) return NULL;

    struct in_addr addr;
    if (plg_parse_ipv4(m->host,&addr)) return "Expected receiver IPv4";
    char port[16], *end;
    plg_json_str(buf,"port",port,sizeof port);
    long p = *port ? strtol(port,&end,10) : 80;
    if ((*port && *end) || p<1 || p>65535) return "Invalid port";

    char user[130], pass[258], auth[600]="";
    plg_json_str(buf,"username",user,sizeof user);
    plg_json_str(buf,"password",pass,sizeof pass);
    if (*user || *pass) {
        if (!*user || !*pass || strchr(user,':') || strlen(user)>128 || strlen(pass)>256)
            return "Check both authentication fields";
        char pair[386], enc[528];
        int n = snprintf(pair,sizeof pair,"%s:%s",user,pass);
        plg_base64((unsigned char *)pair,n,enc,sizeof enc);
        snprintf(auth,sizeof auth,"Authorization: Basic %s\r\n",enc);
    }
    char body[2048];
    int code = plg_http(m->host,(int)p,"GET",key->path,auth,NULL,body,sizeof body,650);
    if (code==401 || code==403) return "Access denied";
    if (code!=200) return "HTTP error or receiver unreachable";
    char result[16];
    plg_json_str(body,"result",result,sizeof result);
    if (strcmp(result,"true") && strcmp(result,"1")) return "OpenWebif did not confirm command";
    return NULL;
}

int main(int argc, char **argv) {
    char path[108], buf[8192];
    int fd = plg_open(argc,argv,"openwebif",path,sizeof path);
    if (fd<0) return 1;
    while (plg_running) {
        int n = plg_recv(fd,buf,sizeof buf,1000);
        if (n<0) break;
        if (!n) continue;
        plg_msg_t m;
        plg_parse(buf,&m);
        const char *err = dispatch(buf,&m);
        if (err) fprintf(stderr,"openwebif: %s\n",err);
        plg_reply(fd,&m,!err,err);
    }
    close(fd);
    unlink(path);
    return 0;
}
