#include "vc.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <unistd.h>

int vc_relay_start(struct vc_app *app)
{
    if (!*app->config.turn_file)
        return 0;
    pid_t parent = getpid();
    pid_t pid = fork();
    if (pid < 0)
        return errno;
    if (!pid) {
        if (prctl(PR_SET_PDEATHSIG, SIGTERM) || getppid() != parent)
            _exit(125);
        execl("/proc/self/exe", "videocalls", "_turn-worker", app->config.turn_file, (char *)NULL);
        _exit(126);
    }
    app->relay_pid = pid;
    return 0;
}

bool vc_relay_config_valid(const struct vc_config *config)
{
    FILE *file = fopen(config->turn_file, "r");
    if (!file) return false;
    bool authenticated = false, secret = false, total = false, user = false;
    bool allowed = true, peer_allowlist = false, peer_denylist = false;
    char line[4096];
    while (fgets(line, sizeof(line), file)) {
        char *entry = line + strspn(line, " \t");
        if (!*entry || *entry == '#' || *entry == '\n') continue;
        entry[strcspn(entry, "\r\n")] = 0;
        char *key = strtok(entry, "= \t");
        if (!key) continue;
        char *value = strtok(NULL, " \t");
        if (!strcmp(key, "use-auth-secret")) authenticated = !value || !strcmp(value, "true");
        else if (!strcmp(key, "static-auth-secret"))
            secret = value && strlen(value) >= 32 &&
                (!*config->turn_secret || vc_secret_equal(value, config->turn_secret));
        else if (!strcmp(key, "total-quota")) total = value && strtol(value, NULL, 10) > 0;
        else if (!strcmp(key, "user-quota")) user = value && strtol(value, NULL, 10) > 0;
        else if (!strcmp(key, "allowed-peer-ip")) peer_allowlist = true;
        else if (!strcmp(key, "denied-peer-ip") && value && !strcmp(value, "0.0.0.0-255.255.255.255"))
            peer_denylist = true;
        else if (!strcmp(key, "no-auth") || !strcmp(key, "allow-loopback-peers"))
            allowed = allowed && config->insecure_loopback && strcmp(key, "no-auth");
    }
    fclose(file);
    return authenticated && secret && total && user && allowed &&
           (config->insecure_loopback || (peer_allowlist && peer_denylist));
}
