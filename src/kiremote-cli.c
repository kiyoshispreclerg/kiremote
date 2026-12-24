/* SPDX-License-Identifier: GPL-3.0-or-later */
/* kiremote-cli: talks to a running kiremoted over its control socket
 * (control.h): list devices, pair, ping, send files. No GTK: the one
 * question it asks (--send's device picker, for the file manager's
 * "Send via Kiremote" service menu) goes to `xisserve --question`, the
 * KiDesktop dialog, one button per device. */
#define _GNU_SOURCE /* realpath, asprintf */
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "cJSON.h"
#include "control.h"
#include "i18n.h"
#include "log.h"
#include "util.h"

#define TIMEOUT_MS 5000
/* The daemon gives up on a pairing after 30 s. */
#define PAIR_WAIT_S 35.0

static const char *socket_path;
static bool json_out;

static void usage(FILE *out)
{
    fprintf(out, _("Usage: %s [OPTION]...\n"
                   "Controls kiremoted, the phone connection daemon.\n"
                   "\n"
                   "  -l, --list            list the devices (paired, and the ones around)\n"
                   "      --status          the daemon's state and the devices\n"
                   "      --schema          list the settings and their defaults\n"
                   "      --get [KEY]       show the settings (or just KEY, as section.key)\n"
                   "      --set KEY=VALUE   change a setting (an empty VALUE: back to the default)\n"
                   "      --unset KEY       back to the default\n"
                   "      --watch           print events (devices, pairing requests, settings)\n"
                   "                        as JSON lines until interrupted\n"
                   "      --json            print the daemon's reply as JSON (with the options above)\n"
                   "  -d, --device ID       the device for the options below (id or name)\n"
                   "      --pair            ask to pair (or accept its request) and wait\n"
                   "      --unpair          unpair (or refuse its request)\n"
                   "      --ping            send a ping\n"
                   "      --ping-msg TEXT   send a ping with a message\n"
                   "      --share FILE      send a file (may be repeated)\n"
                   "      --send FILE...    send files, asking which device first (the\n"
                   "                        file manager's \"Send via Kiremote\" menu; the\n"
                   "                        question is xisserve's, and with -d there is\n"
                   "                        no question)\n"
                   "      --share-text TEXT send text (it goes to the phone's clipboard)\n"
                   "      --share-url URL   send a link (the phone opens it)\n"
                   "      --find-phone      make the phone ring\n"
                   "      --browse-files    mount the phone's files and open them\n"
                   "      --unmount-files   unmount the phone's files\n"
                   "      --stop-ring       stop this computer's sound (when the phone looks for it)\n"
                   "      --mute-call       silence the phone's ringing call\n"
                   "      --refresh         announce this computer on the network again\n"
                   "  -s, --socket PATH     the daemon's control socket\n"
                   "  -V, --version         show the version and exit\n"
                   "  -h, --help            show this help and exit\n"),
            "kiremote-cli");
}

/* Why the last request() failed, for --send's dialog: a service menu has
 * no terminal, so stderr alone would leave the user with nothing. */
static char last_error[1024];

/* Sends req (consumed) and returns the reply, or NULL after printing why. */
static cJSON *request(cJSON *req)
{
    last_error[0] = '\0';
    char *line = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    if (!line)
        return NULL;
    char *raw = kr_control_request(socket_path, line, TIMEOUT_MS);
    free(line);
    if (!raw) {
        snprintf(last_error, sizeof last_error, _("cannot talk to kiremoted at %s: %s"), socket_path,
                 strerror(errno));
        kr_log_error("%s", last_error);
        return NULL;
    }
    cJSON *reply = cJSON_Parse(raw);
    free(raw);
    if (!cJSON_IsObject(reply)) {
        cJSON_Delete(reply);
        snprintf(last_error, sizeof last_error, "%s", _("invalid reply from kiremoted"));
        kr_log_error("%s", last_error);
        return NULL;
    }
    if (!cJSON_IsTrue(cJSON_GetObjectItem(reply, "ok"))) {
        const cJSON *e = cJSON_GetObjectItem(reply, "error");
        snprintf(last_error, sizeof last_error, "%s", cJSON_IsString(e) ? e->valuestring : "?");
        kr_log_error("%s", last_error);
        const cJSON *x;
        cJSON_ArrayForEach(x, cJSON_GetObjectItem(reply, "errors"))
        {
            if (cJSON_IsString(x) && x != cJSON_GetArrayItem(cJSON_GetObjectItem(reply, "errors"), 0))
                kr_log_error("%s", x->valuestring);
        }
        cJSON_Delete(reply);
        return NULL;
    }
    return reply;
}

static cJSON *simple(const char *type, const char *device)
{
    cJSON *req = cJSON_CreateObject();
    cJSON_AddStringToObject(req, "type", type);
    if (device)
        cJSON_AddStringToObject(req, "device", device);
    return req;
}

static const char *str(const cJSON *o, const char *key)
{
    const cJSON *v = cJSON_GetObjectItem(o, key);
    return cJSON_IsString(v) ? v->valuestring : "";
}

static bool flag(const cJSON *o, const char *key)
{
    return cJSON_IsTrue(cJSON_GetObjectItem(o, key));
}

static void print_device(const cJSON *dev)
{
    const char *state = str(dev, "state");
    bool paired = flag(dev, "paired"), reachable = flag(dev, "reachable");
    const char *what;
    if (strcmp(state, "requested_by_peer") == 0)
        what = _("asks to pair");
    else if (strcmp(state, "requested") == 0)
        what = _("waiting for it to accept the pairing");
    else if (paired)
        what = reachable ? _("paired and reachable") : _("paired, not reachable");
    else
        what = _("reachable, not paired");
    printf("- %s: %s (%s", str(dev, "name"), str(dev, "id"), what);
    if (*str(dev, "key"))
        printf(_(", verification key %s"), str(dev, "key"));
    const cJSON *bat = cJSON_GetObjectItem(dev, "battery");
    if (cJSON_IsObject(bat)) {
        double charge = cJSON_GetObjectItem(bat, "charge") ? cJSON_GetObjectItem(bat, "charge")->valuedouble : 0;
        printf(flag(bat, "charging") ? _(", battery %d%% (charging)") : _(", battery %d%%"), (int)charge);
    }
    const cJSON *sig = cJSON_GetObjectItem(dev, "signal");
    if (cJSON_IsObject(sig)) {
        const cJSON *lv = cJSON_GetObjectItem(sig, "strength");
        printf(_(", signal %s %d/4"), str(sig, "type"), cJSON_IsNumber(lv) ? (int)lv->valuedouble : 0);
    }
    printf(")\n");
}

/* With --json: the reply as the daemon sent it. */
static void print_json(const cJSON *reply)
{
    char *txt = cJSON_Print(reply);
    if (txt)
        puts(txt);
    free(txt);
}

static int status(void)
{
    cJSON *reply = request(simple("status", NULL));
    if (!reply)
        return 1;
    if (json_out) {
        print_json(reply);
    } else {
        printf(_("%s (%s), id %s, kiremoted %s, pid %d\n"), str(reply, "name"), str(reply, "type"), str(reply, "id"),
               str(reply, "version"), (int)cJSON_GetObjectItem(reply, "pid")->valuedouble);
        const cJSON *dev;
        cJSON_ArrayForEach(dev, cJSON_GetObjectItem(reply, "devices")) print_device(dev);
    }
    cJSON_Delete(reply);
    return 0;
}

static int schema(void)
{
    cJSON *reply = request(simple("config-schema", NULL));
    if (!reply)
        return 1;
    if (json_out) {
        print_json(reply);
        cJSON_Delete(reply);
        return 0;
    }
    const cJSON *g, *st;
    cJSON_ArrayForEach(g, cJSON_GetObjectItem(reply, "groups"))
    {
        printf("%s\n", str(g, "label"));
        cJSON_ArrayForEach(st, cJSON_GetObjectItem(reply, "settings"))
        {
            if (strcmp(str(st, "group"), str(g, "id")) != 0)
                continue;
            printf("  %s [%s]%s\n    %s: %s\n", str(st, "key"), str(st, "type"),
                   flag(st, "restart") ? _(" (needs a restart)") : "", str(st, "label"), str(st, "help"));
        }
    }
    cJSON_Delete(reply);
    return 0;
}

static int get(const char *key)
{
    cJSON *reply = request(simple("config-get", NULL));
    if (!reply)
        return 1;
    int rc = 0;
    const cJSON *values = cJSON_GetObjectItem(reply, "values"), *v;
    if (json_out) {
        print_json(reply);
    } else if (key) {
        v = cJSON_GetObjectItem(values, key);
        if (cJSON_IsString(v))
            puts(v->valuestring);
        else {
            kr_log_error(_("unknown setting"));
            rc = 1;
        }
    } else {
        cJSON_ArrayForEach(v, values) printf("%s = %s\n", v->string, v->valuestring);
    }
    cJSON_Delete(reply);
    return rc;
}

static int set(const char *key, const char *value)
{
    cJSON *req = simple("config-set", NULL);
    cJSON_AddStringToObject(req, "key", key);
    cJSON_AddStringToObject(req, "value", value);
    cJSON *reply = request(req);
    if (!reply)
        return 1;
    if (json_out)
        print_json(reply);
    else if (flag(reply, "restart"))
        printf(_("Saved. It takes effect when kiremoted starts again.\n"));
    cJSON_Delete(reply);
    return 0;
}

static int watch(void)
{
    int fd = kr_control_connect(socket_path);
    if (fd < 0) {
        kr_log_error(_("cannot talk to kiremoted at %s: %s"), socket_path, strerror(errno));
        return 1;
    }
    static const char sub[] = "{\"type\":\"subscribe\"}\n";
    if (write(fd, sub, sizeof sub - 1) != (ssize_t)(sizeof sub - 1)) {
        close(fd);
        return 1;
    }
    FILE *in = fdopen(fd, "r");
    char *line = NULL;
    size_t cap = 0;
    bool first = true;
    while (in && getline(&line, &cap, in) > 0) {
        if (first) { /* the reply to "subscribe" */
            first = false;
            continue;
        }
        fputs(line, stdout);
        fflush(stdout);
    }
    free(line);
    if (in)
        fclose(in);
    kr_log_error(_("kiremoted closed the connection"));
    return 1;
}

static int list(void)
{
    cJSON *reply = request(simple("devices", NULL));
    if (!reply)
        return 1;
    const cJSON *a = cJSON_GetObjectItem(reply, "devices"), *dev;
    int n = cJSON_GetArraySize(a);
    cJSON_ArrayForEach(dev, a) print_device(dev);
    printf(ngettext("%d device found\n", "%d devices found\n", (unsigned long)n), n);
    cJSON_Delete(reply);
    return 0;
}

/* The device's entry in a "devices" reply, by id. */
static cJSON *lookup(const char *id)
{
    cJSON *reply = request(simple("devices", NULL));
    if (!reply)
        return NULL;
    cJSON *dev;
    cJSON_ArrayForEach(dev, cJSON_GetObjectItem(reply, "devices"))
    {
        if (strcmp(str(dev, "id"), id) == 0) {
            cJSON *copy = cJSON_Duplicate(dev, true);
            cJSON_Delete(reply);
            return copy;
        }
    }
    cJSON_Delete(reply);
    return NULL;
}

static void sleep_ms(long ms)
{
    struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000};
    nanosleep(&ts, NULL);
}

static int pair(const char *device)
{
    cJSON *reply = request(simple("pair", device));
    if (!reply)
        return 1;
    const cJSON *dev = cJSON_GetObjectItem(reply, "device");
    char id[64], name[160], key[16] = "";
    snprintf(id, sizeof id, "%s", str(dev, "id"));
    snprintf(name, sizeof name, "%s", str(dev, "name"));
    bool paired = flag(dev, "paired");
    cJSON_Delete(reply);

    bool shown = false;
    double start = kr_now();
    while (!paired && kr_now() - start < PAIR_WAIT_S) {
        cJSON *d = lookup(id);
        if (!d)
            break;
        paired = flag(d, "paired");
        const char *state = str(d, "state");
        if (!shown && *str(d, "key")) {
            snprintf(key, sizeof key, "%s", str(d, "key"));
            printf(_("Verification key: %s\nCheck that %s shows the same key and accept "
                     "there.\n"),
                   key, name);
            fflush(stdout);
            shown = true;
        }
        bool over = strcmp(state, "none") == 0;
        cJSON_Delete(d);
        if (paired || over)
            break;
        sleep_ms(250);
    }
    if (paired) {
        printf(_("Paired with %s.\n"), name);
        return 0;
    }
    kr_log_error(_("pairing with %s did not complete (refused, canceled or timed out; see the "
                   "daemon's log)"),
                 name);
    return 1;
}

/* ---- --send: the file manager's "Send via Kiremote" ---------------------- */

/* xisserve --question takes at most 8 buttons; one is Cancel. */
#define SEND_MAX_DEVICES 7

/* Asks through `xisserve --question` (the KiDesktop dialog: a label and a
 * row of buttons, no shell, so a device name is just an argument). The
 * buttons answer 1..n_labels in order; returns the one clicked, or 0 when
 * the dialog was dismissed or xisserve could not run. The last button is
 * the dialog's default (Enter), so callers put the safe answer last. */
static int ask_question(const char *text, const char *const *labels, int n_labels)
{
    char *text_arg = NULL, *button_args[8] = {0};
    char *argv[16];
    int n = 0;
    if (asprintf(&text_arg, "--text=%s", text) < 0)
        return 0;
    argv[n++] = "xisserve";
    argv[n++] = "--question";
    argv[n++] = "--title=Kiremote";
    argv[n++] = text_arg;
    for (int i = 0; i < n_labels && i < 8; i++) {
        if (asprintf(&button_args[i], "--button=%s:%d", labels[i], i + 1) < 0)
            button_args[i] = NULL;
        else
            argv[n++] = button_args[i];
    }
    argv[n] = NULL;

    int answer = 0;
    int fds[2];
    pid_t pid = -1;
    if (pipe(fds) == 0) {
        pid = fork();
        if (pid == 0) {
            dup2(fds[1], STDOUT_FILENO);
            close(fds[0]);
            close(fds[1]);
            execvp("xisserve", argv);
            _exit(127);
        }
        close(fds[1]);
        if (pid > 0) {
            char buf[32];
            ssize_t got = 0, r;
            while (got < (ssize_t)sizeof buf - 1 && (r = read(fds[0], buf + got, sizeof buf - 1 - (size_t)got)) > 0)
                got += r;
            buf[got] = '\0';
            /* Only stdout counts: dismissed, the dialog exits 1 with no
             * output, which the exit code alone cannot tell from "1". */
            if (got > 0)
                answer = atoi(buf);
            int status;
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
                ;
        }
        close(fds[0]);
    }
    if (pid <= 0)
        kr_log_error(_("cannot run xisserve --question: %s"), strerror(errno));
    free(text_arg);
    for (int i = 0; i < 8; i++)
        free(button_args[i]);
    return answer;
}

/* An error the user has to see, in a dialog: from a service menu there is
 * no terminal for stderr to reach. */
static void show_message(const char *text)
{
    const char *labels[] = {_("OK")};
    kr_log_error("%s", text);
    ask_question(text, labels, 1);
}

/* The settings tab, where pairing and the device list live. Detached: this
 * process is done once the dialog closes. */
static void open_kiremote_tab(void)
{
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
        }
        execlp("kiconf", "kiconf", "--tab", "kiremote", (char *)NULL);
        _exit(127);
    }
}

/* "No device to send to", with a way to where devices are paired. */
static int no_device(const char *text)
{
    const char *labels[] = {_("Open Kiremote"), _("Close")};
    kr_log_error("%s", text);
    if (ask_question(text, labels, 2) == 1)
        open_kiremote_tab();
    return 1;
}

/* Sends files (consumed) to device_id; name is for the terminal line. */
static int share_to(const char *device_id, const char *name, cJSON *files, int n_files)
{
    cJSON *req = simple("share", device_id);
    cJSON_AddItemToObject(req, "paths", files);
    cJSON *reply = request(req);
    if (!reply) {
        show_message(last_error[0] ? last_error : _("cannot send the files"));
        return 1;
    }
    cJSON_Delete(reply);
    printf(ngettext("Sending %d file to %s.\n", "Sending %d files to %s.\n", (unsigned long)n_files), n_files, name);
    return 0;
}

static int send_files(const char *device, char **paths, int n_paths)
{
    cJSON *files = cJSON_CreateArray();
    for (int i = 0; i < n_paths; i++) {
        char abs[PATH_MAX], msg[PATH_MAX + 128];
        struct stat st;
        if (!realpath(paths[i], abs)) {
            snprintf(msg, sizeof msg, _("cannot send %s: %s"), paths[i], strerror(errno));
            show_message(msg);
            cJSON_Delete(files);
            return 1;
        }
        if (stat(abs, &st) != 0 || !S_ISREG(st.st_mode)) {
            snprintf(msg, sizeof msg, _("cannot send %s: %s"), paths[i], _("not a regular file"));
            show_message(msg);
            cJSON_Delete(files);
            return 1;
        }
        cJSON_AddItemToArray(files, cJSON_CreateString(abs));
    }

    if (device) /* -d: no question, the caller already chose */
        return share_to(device, device, files, n_paths);

    cJSON *reply = request(simple("devices", NULL));
    if (!reply) {
        char msg[sizeof last_error + 128];
        snprintf(msg, sizeof msg, "%s\n\n%s", _("Cannot talk to kiremoted. Is it running?"), last_error);
        cJSON_Delete(files);
        return no_device(msg);
    }

    /* Only paired and reachable devices can take files; the daemon would
     * refuse the rest, so they do not get a button. */
    char *ids[SEND_MAX_DEVICES], *names[SEND_MAX_DEVICES], *types[SEND_MAX_DEVICES];
    int shown = 0, eligible = 0;
    const cJSON *dev;
    cJSON_ArrayForEach(dev, cJSON_GetObjectItem(reply, "devices"))
    {
        if (!flag(dev, "paired") || !flag(dev, "reachable"))
            continue;
        eligible++;
        if (shown < SEND_MAX_DEVICES) {
            ids[shown] = strdup(str(dev, "id"));
            names[shown] = strdup(str(dev, "name"));
            types[shown] = strdup(str(dev, "type"));
            shown++;
        }
    }
    cJSON_Delete(reply);

    if (eligible == 0) {
        cJSON_Delete(files);
        return no_device(_("No paired device is reachable.\n\n"
                           "Pair a device, or bring it onto this network, then try again."));
    }

    /* One button per device, Cancel last (it is the Enter default, so a
     * stray Enter sends nothing). Two devices with the same name get their
     * type after it, or the buttons would be identical. */
    char *labels[SEND_MAX_DEVICES + 1];
    for (int i = 0; i < shown; i++) {
        bool dup = false;
        for (int j = 0; j < shown; j++)
            dup |= j != i && strcmp(names[i], names[j]) == 0;
        if (!dup || !types[i][0] || asprintf(&labels[i], "%s (%s)", names[i], types[i]) < 0)
            labels[i] = strdup(names[i]);
    }
    labels[shown] = strdup(_("Cancel"));

    char text[256];
    snprintf(text, sizeof text, ngettext("Send %d file to which device?", "Send %d files to which device?",
                                         (unsigned long)n_paths),
             n_paths);
    if (eligible > shown) {
        size_t len = strlen(text);
        snprintf(text + len, sizeof text - len, _("\n(only the first %d devices are shown)"), shown);
    }
    int answer = ask_question(text, (const char *const *)labels, shown + 1);

    int rc;
    if (answer >= 1 && answer <= shown) {
        rc = share_to(ids[answer - 1], names[answer - 1], files, n_paths);
    } else { /* Cancel, Escape or the close button: not an error */
        cJSON_Delete(files);
        rc = 0;
    }
    for (int i = 0; i < shown; i++) {
        free(ids[i]);
        free(names[i]);
        free(types[i]);
        free(labels[i]);
    }
    free(labels[shown]);
    return rc;
}

int main(int argc, char **argv)
{
    kr_i18n_init();
    kr_log_init("kiremote-cli");

    enum { O_PAIR = 256, O_UNPAIR, O_PING, O_PING_MSG, O_SHARE, O_SEND, O_REFRESH, O_FIND, O_STOP_RING, O_MUTE, O_SHARE_TEXT, O_SHARE_URL, O_BROWSE, O_UNMOUNT,
           O_STATUS, O_SCHEMA, O_GET, O_SET, O_UNSET, O_WATCH, O_JSON };
    static const struct option longopts[] = {
        {"list", no_argument, NULL, 'l'},
        {"status", no_argument, NULL, O_STATUS},
        {"schema", no_argument, NULL, O_SCHEMA},
        {"get", optional_argument, NULL, O_GET},
        {"set", required_argument, NULL, O_SET},
        {"unset", required_argument, NULL, O_UNSET},
        {"watch", no_argument, NULL, O_WATCH},
        {"json", no_argument, NULL, O_JSON},
        {"device", required_argument, NULL, 'd'},
        {"pair", no_argument, NULL, O_PAIR},
        {"unpair", no_argument, NULL, O_UNPAIR},
        {"ping", no_argument, NULL, O_PING},
        {"ping-msg", required_argument, NULL, O_PING_MSG},
        {"share", required_argument, NULL, O_SHARE},
        {"send", no_argument, NULL, O_SEND},
        {"refresh", no_argument, NULL, O_REFRESH},
        {"share-text", required_argument, NULL, O_SHARE_TEXT},
        {"share-url", required_argument, NULL, O_SHARE_URL},
        {"find-phone", no_argument, NULL, O_FIND},
        {"browse-files", no_argument, NULL, O_BROWSE},
        {"unmount-files", no_argument, NULL, O_UNMOUNT},
        {"stop-ring", no_argument, NULL, O_STOP_RING},
        {"mute-call", no_argument, NULL, O_MUTE},
        {"socket", required_argument, NULL, 's'},
        {"version", no_argument, NULL, 'V'},
        {"help", no_argument, NULL, 'h'},
        {NULL, 0, NULL, 0},
    };
    const char *device = NULL, *ping_msg = NULL;
    bool do_list = false, do_pair = false, do_unpair = false, do_ping = false, do_refresh = false;
    bool do_find = false, do_stop_ring = false, do_mute = false, do_browse = false, do_unmount = false;
    const char *share_text = NULL, *share_url = NULL;
    bool do_status = false, do_schema = false, do_get = false, do_watch = false, do_send = false;
    const char *get_key = NULL, *set_arg = NULL, *unset_key = NULL;
    cJSON *files = cJSON_CreateArray();
    int c;
    while ((c = getopt_long(argc, argv, "ld:s:Vh", longopts, NULL)) != -1) {
        switch (c) {
        case 'l':
            do_list = true;
            break;
        case 'd':
            device = optarg;
            break;
        case O_STATUS:
            do_status = true;
            break;
        case O_SCHEMA:
            do_schema = true;
            break;
        case O_GET:
            do_get = true;
            get_key = optarg;
            break;
        case O_SET:
            set_arg = optarg;
            break;
        case O_UNSET:
            unset_key = optarg;
            break;
        case O_WATCH:
            do_watch = true;
            break;
        case O_JSON:
            json_out = true;
            break;
        case O_PAIR:
            do_pair = true;
            break;
        case O_UNPAIR:
            do_unpair = true;
            break;
        case O_PING:
            do_ping = true;
            break;
        case O_PING_MSG:
            do_ping = true;
            ping_msg = optarg;
            break;
        case O_SHARE: {
            char abs[PATH_MAX];
            if (!realpath(optarg, abs)) {
                kr_log_error(_("cannot send %s: %s"), optarg, strerror(errno));
                cJSON_Delete(files);
                return 1;
            }
            cJSON_AddItemToArray(files, cJSON_CreateString(abs));
            break;
        }
        case O_SEND:
            do_send = true;
            break;
        case O_REFRESH:
            do_refresh = true;
            break;
        case O_SHARE_TEXT:
            share_text = optarg;
            break;
        case O_SHARE_URL:
            share_url = optarg;
            break;
        case O_FIND:
            do_find = true;
            break;
        case O_BROWSE:
            do_browse = true;
            break;
        case O_UNMOUNT:
            do_unmount = true;
            break;
        case O_STOP_RING:
            do_stop_ring = true;
            break;
        case O_MUTE:
            do_mute = true;
            break;
        case 's':
            socket_path = optarg;
            break;
        case 'V':
            printf("kiremote-cli %s\n", KR_VERSION);
            cJSON_Delete(files);
            return 0;
        case 'h':
            usage(stdout);
            cJSON_Delete(files);
            return 0;
        default:
            usage(stderr);
            cJSON_Delete(files);
            return 2;
        }
    }
    bool per_device = do_pair || do_unpair || do_ping || do_find || do_mute || do_browse || do_unmount || share_text || share_url ||
                      cJSON_GetArraySize(files);
    /* "--get KEY": an optional argument only takes "--get=KEY" in getopt. */
    if (do_get && !get_key && optind < argc)
        get_key = argv[optind++];
    bool daemon_wide = do_list || do_refresh || do_stop_ring || do_status || do_schema || do_get || do_watch ||
                       set_arg || unset_key;
    if (set_arg && !strchr(set_arg, '=')) {
        kr_log_error(_("--set wants KEY=VALUE"));
        usage(stderr);
        cJSON_Delete(files);
        return 2;
    }
    /* --send stands alone (with -d/-s): its files are the positional
     * arguments, which is what a service menu's %F expands to. */
    if (do_send) {
        if (optind >= argc || per_device || daemon_wide || json_out) {
            if (optind >= argc)
                kr_log_error(_("--send wants at least one file"));
            usage(stderr);
            cJSON_Delete(files);
            return 2;
        }
    } else if (optind < argc || (!per_device && !daemon_wide) || (per_device && !device)) {
        if (per_device && !device)
            kr_log_error(_("say which device with -d"));
        usage(stderr);
        cJSON_Delete(files);
        return 2;
    }

    char def[KR_PATH_MAX];
    if (!socket_path) {
        if (!kr_control_default_path(def, sizeof def)) {
            cJSON_Delete(files);
            return 1;
        }
        socket_path = def;
    }

    if (do_send) {
        cJSON_Delete(files);
        return send_files(device, argv + optind, argc - optind);
    }

    int rc = 0;
    if (set_arg) {
        char *copy = strdup(set_arg);
        char *eq = copy ? strchr(copy, '=') : NULL;
        if (eq) {
            *eq = '\0';
            rc |= set(copy, eq + 1);
        }
        free(copy);
    }
    if (unset_key)
        rc |= set(unset_key, "");
    if (do_refresh) {
        cJSON *r = request(simple("refresh", NULL));
        rc |= !r;
        cJSON_Delete(r);
    }
    if (do_stop_ring) {
        cJSON *r = request(simple("stop-ring", NULL));
        rc |= !r;
        cJSON_Delete(r);
    }
    if (do_unpair) {
        cJSON *r = request(simple("unpair", device));
        rc |= !r;
        cJSON_Delete(r);
    }
    if (do_pair)
        rc |= pair(device);
    if (do_ping && !rc) {
        cJSON *req = simple("ping", device);
        if (ping_msg)
            cJSON_AddStringToObject(req, "message", ping_msg);
        cJSON *r = request(req);
        rc |= !r;
        cJSON_Delete(r);
    }
    if (share_text && !rc) {
        cJSON *req = simple("share-text", device);
        cJSON_AddStringToObject(req, "text", share_text);
        cJSON *r = request(req);
        rc |= !r;
        cJSON_Delete(r);
    }
    if (share_url && !rc) {
        cJSON *req = simple("share-url", device);
        cJSON_AddStringToObject(req, "url", share_url);
        cJSON *r = request(req);
        rc |= !r;
        cJSON_Delete(r);
    }
    if ((do_find || do_mute) && !rc) {
        cJSON *r = request(simple(do_find ? "find-phone" : "mute-call", device));
        rc |= !r;
        cJSON_Delete(r);
    }
    if ((do_browse || do_unmount) && !rc) {
        cJSON *r = request(simple(do_browse ? "browse-files" : "unmount-files", device));
        rc |= !r;
        cJSON_Delete(r);
    }
    if (cJSON_GetArraySize(files) && !rc) {
        cJSON *req = simple("share", device);
        cJSON_AddItemToObject(req, "paths", files);
        files = NULL;
        cJSON *r = request(req);
        rc |= !r;
        cJSON_Delete(r);
    }
    if (do_list)
        rc |= list();
    if (do_status)
        rc |= status();
    if (do_schema)
        rc |= schema();
    if (do_get)
        rc |= get(get_key);
    if (do_watch)
        rc |= watch();
    cJSON_Delete(files);
    return rc;
}
