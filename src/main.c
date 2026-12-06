#include "vc.h"

#include <errno.h>
#include <openssl/ssl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/wait.h>
#include <unistd.h>

static int signal_fd = -1;

static void goodbye(void *arg)
{
    (void)arg;
    re_cancel();
}

static void signal_ready(int flags, void *arg)
{
    if (!(flags & FD_READ)) return;
    struct vc_app *app = arg;
    struct signalfd_siginfo signal;
    if (read(signal_fd, &signal, sizeof(signal)) != sizeof(signal))
        return;
    if (signal.ssi_signo == SIGUSR1) {
        app->draining = true;
        fprintf(stderr, "{\"event\":\"draining\"}\n");
        return;
    }
    if (signal.ssi_signo == SIGHUP) {
        struct vc_config proposed;
        int err = vc_config_read(&proposed, app->config_path, app->config.role);
        if (!err && proposed.node_count == app->config.node_count) {
            bool drain[VC_MAX_NODES];
            for (size_t i = 0; i < proposed.node_count; i++) {
                const struct vc_node *current = &app->config.nodes[i];
                struct vc_node *updated = &proposed.nodes[i];
                drain[i] = updated->configured_drain;
                updated->configured_drain = current->configured_drain;
                updated->last_seen = current->last_seen;
                updated->ingress_kbps = current->ingress_kbps;
                updated->egress_kbps = current->egress_kbps;
                updated->pps = current->pps;
                updated->cpu_pct = current->cpu_pct;
                updated->relay_pct = current->relay_pct;
                updated->draining = current->draining;
                updated->pressure = current->pressure;
                updated->participants = current->participants;
            }
            if (!memcmp(&proposed, &app->config, sizeof(proposed))) {
                for (size_t i = 0; i < proposed.node_count; i++)
                    app->config.nodes[i].configured_drain = drain[i];
                fprintf(stderr, "{\"event\":\"configuration_reloaded\"}\n");
                return;
            }
        }
        fprintf(stderr, "{\"event\":\"configuration_rejected\",\"reason\":\"invalid_or_requires_restart\"}\n");
        return;
    }
    if (app->stopping) {
        re_cancel();
        return;
    }
    app->draining = true;
    app->stopping = true;
    fprintf(stderr, "{\"event\":\"shutdown\"}\n");
    if (app->online)
        tmr_start(&app->shutdown, 10000, goodbye, app);
    else
        re_cancel();
}

static void on_heartbeat(int err, const struct http_msg *msg, void *arg)
{
    struct vc_app *app = arg;
    app->heartbeat = NULL;
    if (err || !msg || msg->scode != 200) {
        fprintf(stderr, "{\"event\":\"heartbeat_failed\"}\n");
        return;
    }
    cJSON *body = vc_parse(mbuf_buf(msg->mb), mbuf_get_left(msg->mb));
    vc_media_validate(app, cJSON_GetObjectItemCaseSensitive(body, "disconnect"));
    cJSON_Delete(body);
}

static void heartbeat(struct vc_app *app)
{
    if (app->config.role != VC_MEDIA || !app->client || app->heartbeat)
        return;
    struct vc_node *node = vc_node(&app->config, app->config.node_id);
    char url[VC_URL + 32];
    cJSON *body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "id", node->id);
    cJSON_AddNumberToObject(body, "ingressKbps", node->ingress_kbps);
    cJSON_AddNumberToObject(body, "egressKbps", node->egress_kbps);
    cJSON_AddNumberToObject(body, "pps", node->pps);
    cJSON_AddNumberToObject(body, "cpuPercent", node->cpu_pct);
    cJSON_AddBoolToObject(body, "draining", app->draining || node->draining || node->configured_drain);
    cJSON_AddItemToObject(body, "participants", vc_media_snapshot(app));
    char *payload = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (!payload) return;
    snprintf(url, sizeof(url), "%s/v1/nodes/heartbeat", app->config.control_url);
    int err = http_request(&app->heartbeat, app->client, "POST", url, on_heartbeat, NULL, NULL, app,
                 "Authorization: Bearer %s\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n\r\n%s",
                 node->heartbeat_key, strlen(payload), payload);
    cJSON_free(payload);
    if (err) on_heartbeat(err, NULL, app);
}

static uint64_t cpu_ms(void)
{
    struct rusage usage;
    if (getrusage(RUSAGE_SELF, &usage)) return 0;
    return (uint64_t)(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) * 1000 +
           (uint64_t)(usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1000;
}

static void tick(void *arg)
{
    struct vc_app *app = arg;
    static struct vc_metrics previous;
    static uint64_t last, cpu;
    uint64_t now = tmr_jiffies(), elapsed = now - last;
    if (app->relay_pid > 0) {
        int status;
        if (waitpid(app->relay_pid, &status, WNOHANG) == app->relay_pid) {
            app->relay_failed = true;
            app->relay_pid = 0;
            fprintf(stderr, "{\"event\":\"turn_worker_exited\",\"status\":%d}\n", status);
            if (app->config.role == VC_TURN) re_cancel();
        }
    }
    vc_media_tick(app);
    if (elapsed >= 3000) {
        struct vc_node *node = vc_node(&app->config, app->config.node_id);
        uint64_t used = cpu_ms();
        if (last && node) {
            const struct vc_metrics *m = &app->metrics;
            node->ingress_kbps = (int)((m->ingress - previous.ingress) * 8 / elapsed);
            node->egress_kbps = (int)((m->egress - previous.egress) * 8 / elapsed);
            node->pps = (int)(((m->egress_packets - previous.egress_packets) +
                              (m->ingress_packets - previous.ingress_packets)) * 1000 / elapsed);
            unsigned percent = (unsigned)((used - cpu) * 100 / elapsed);
            node->cpu_pct = (int)(percent > 100 ? 100 : percent);
            const struct vc_profile *profile = vc_profile(&app->config, node->profile);
            if ((node->egress_kbps > profile->egress_mbps * 900 ||
                 node->pps > profile->pps * 9 / 10 || node->cpu_pct > 90) && node->pressure < 3)
                node->pressure++;
            else if (node->pressure && node->egress_kbps < profile->egress_mbps * 700 &&
                     node->pps < profile->pps * 7 / 10 && node->cpu_pct < 65)
                node->pressure--;
        }
        cpu = used;
        previous = app->metrics;
        last = now;
        heartbeat(app);
    }
    vc_control_tick(app);
    if (app->stopping && !app->online)
        re_cancel();
    else
        tmr_start(&app->timer, 500, tick, app);
}

static int client(struct vc_app *app)
{
    struct sa servers[8];
    uint32_t count = sizeof(servers) / sizeof(*servers);
    struct dnsc *dns = NULL;
    int err = dns_srv_get(NULL, 0, servers, &count);
    if (err || !count) {
        count = 0;
        err = 0;
    }
    if (!err) err = dnsc_alloc(&dns, NULL, servers, count);
    if (!err) err = http_client_alloc(&app->client, dns);
    mem_deref(dns);
    if (!err && (!app->config.insecure_loopback || *app->config.webhook_url))
        err = http_client_add_ca(app->client, app->config.ca_file);
    if (!err) {
        struct http_conf conf = { .conn_timeout = 4000, .recv_timeout = 4000, .idle_timeout = 5000 };
        http_client_set_config(app->client, &conf);
        http_client_set_bufsize_max(app->client, 32768);
    }
    return err;
}

static int serve(struct vc_app *app)
{
    struct re_fhs *signal_handle = NULL;
    int err = libre_init();
    if (err) return err;
    signal(SIGPIPE, SIG_IGN);
    if (vc_has_control(app)) err = vc_control_open(app);
    if (!err && vc_has_media(app)) err = vc_media_start(app);
    if (!err && (*app->config.webhook_url || app->config.role == VC_MEDIA)) err = client(app);
    if (!err && app->config.role != VC_TURN) err = vc_http_start(app);
    if (!err) err = vc_relay_start(app);

    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGHUP);
    sigaddset(&signals, SIGUSR1);
    sigaddset(&signals, SIGTERM);
    sigaddset(&signals, SIGINT);
    if (!err && (sigprocmask(SIG_BLOCK, &signals, NULL) ||
        (signal_fd = signalfd(-1, &signals, SFD_CLOEXEC | SFD_NONBLOCK)) < 0))
        err = errno;
    if (!err) err = fd_listen(&signal_handle, signal_fd, FD_READ, signal_ready, app);
    if (!err) {
        fprintf(stderr, "{\"event\":\"started\",\"role\":%d,\"relayWorker\":%s}\n",
                app->config.role, app->relay_pid > 0 ? "true" : "false");
        tmr_start(&app->timer, 10, tick, app);
        err = re_main(NULL);
    }

    tmr_cancel(&app->timer);
    tmr_cancel(&app->shutdown);
    fd_close(signal_handle);
    if (signal_fd >= 0) close(signal_fd);
    vc_media_end(app, NULL, NULL);
    mem_deref(app->heartbeat);
    mem_deref(app->webhook);
    mem_deref(app->client);
    mem_deref(app->ws);
    mem_deref(app->http);
    mem_deref(app->dtls);
    if (app->db) sqlite3_close(app->db);
    for (size_t i = 0; i < app->config.node_count; i++) cJSON_Delete(app->config.nodes[i].participants);
    if (app->relay_pid > 0) {
        kill(app->relay_pid, SIGTERM);
        while (waitpid(app->relay_pid, NULL, 0) < 0 && errno == EINTR) {}
    }
    libre_close();
    return err ? err : app->relay_failed ? EIO : 0;
}

static void usage(FILE *out)
{
    fputs("videocalls " VC_VERSION "\n"
          "  videocalls serve [--config FILE] [--role all|control|media|turn]\n"
          "  videocalls check-config [--config FILE] [--role all|control|media|turn]\n"
          "  videocalls version\n", out);
}

int main(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[1], "_turn-worker")) {
        char *turn_argv[] = { "videocalls-turn", "-c", argv[2], "--no-cli", "--no-tcp-relay",
            "--no-multicast-peers", "--log-file=stdout", "--simple-log", "--pidfile=/dev/null", NULL };
        return vc_coturn_main((int)(sizeof(turn_argv) / sizeof(*turn_argv) - 1), turn_argv);
    }
    if (argc == 2 && !strcmp(argv[1], "version")) {
        puts("videocalls " VC_VERSION);
        return 0;
    }
    if (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
        usage(stdout);
        return 0;
    }
    if (argc < 2 || (strcmp(argv[1], "serve") && strcmp(argv[1], "check-config"))) {
        usage(stderr);
        return 2;
    }
    const char *path = "/etc/videocalls/config.json";
    enum vc_role role = VC_ALL;
    for (int i = 2; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--config")) path = argv[i + 1];
        else if (!strcmp(argv[i], "--role")) {
            const char *name = argv[i + 1];
            if (!strcmp(name, "all")) role = VC_ALL;
            else if (!strcmp(name, "control")) role = VC_CONTROL;
            else if (!strcmp(name, "media")) role = VC_MEDIA;
            else if (!strcmp(name, "turn")) role = VC_TURN;
            else { usage(stderr); return 2; }
        } else { usage(stderr); return 2; }
    }
    if (argc % 2 || strlen(path) >= VC_PATH) { usage(stderr); return 2; }

    struct vc_app *app = calloc(1, sizeof(*app));
    if (!app) return 1;
    strcpy(app->config_path, path);
    int err = vc_config_read(&app->config, path, role);
    if (err) {
        fprintf(stderr, "Invalid or unreadable config %s (%s)\n", path, strerror(err));
        free(app);
        return 1;
    }
    if (!strcmp(argv[1], "check-config")) {
        puts("Configuration valid");
        free(app);
        return 0;
    }
    err = serve(app);
    if (err) fprintf(stderr, "Service exited with error %s\n", strerror(err));
    free(app);
    return err != 0;
}
