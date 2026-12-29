#define _POSIX_C_SOURCE 200809L
#include "transport.h"
#include <curl/curl.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

static long resident_kib(void) {
  FILE *status = fopen("/proc/self/status", "r");
  if (!status) return -1;
  char line[256]; long value = -1;
  while (fgets(line, sizeof(line), status)) if (sscanf(line, "VmRSS: %ld kB", &value) == 1) break;
  fclose(status); return value;
}

/* Count descriptors in this process, including inherited sockets, not routes
 * or distinct connections. A partial or inaccessible snapshot is unknown. */
static int socket_fds(void) {
  DIR *directory = opendir("/proc/self/fd");
  if (!directory) return -1;
  int count = 0;
  for (;;) {
    errno = 0;
    struct dirent *entry = readdir(directory);
    if (!entry) {
      if (errno) count = -1;
      break;
    }
    if (entry->d_name[0] == '.') continue;
    char target[64];
    ssize_t length = readlinkat(dirfd(directory), entry->d_name, target, sizeof(target));
    if (length < 0) { count = -1; break; }
    if (length >= 8 && !memcmp(target, "socket:[", 8)) ++count;
  }
  closedir(directory);
  return count;
}

/* One child process runs exactly one case. Zero denotes the unpaired suite.
 * Both protocols carry a three-digit identity with equal wire overhead. */
static int trial_id;

static int submit_wave(fc_transport *t, int wave, int width, int fresh_requests,
                       const char *first, const char *second) {
  for (int request = 1; request <= width; ++request) {
    int attempt = request + 2 * wave;
    char payload[96];
    const char *prompt = request == 1 ? "alpha" : "beta";
    int length = trial_id
      ? snprintf(payload, sizeof(payload), "{\"prompt\":\"%s\",\"attempt\":%d,\"trial\":%d}",
                 prompt, attempt, trial_id)
      : snprintf(payload, sizeof(payload), "{\"prompt\":\"%s\",\"attempt\":%d}", prompt, attempt);
    if (length < 0 || (size_t)length >= sizeof(payload) ||
        fc_submit(t, fresh_requests ? attempt : request, attempt,
                  request == 1 ? first : second, payload, (size_t)length))
      return -1;
  }
  return 0;
}

static void print_event(const fc_event *event) {
  printf("event\t%llu\t%llu\t%d\t", (unsigned long long)event->request,
         (unsigned long long)event->attempt, event->kind);
  /* Fixture data is escaped to one TSV field. Model payload remains bytes. */
  for (size_t i = 0; i < event->length; ++i) {
    unsigned char byte = (unsigned char)event->text[i];
    if (byte == '\n') fputs("\\n", stdout);
    else if (byte == '\r') fputs("\\r", stdout);
    else if (byte == '\t') fputs("\\t", stdout);
    else if (byte == '\\') fputs("\\\\", stdout);
    else if (byte < 32) printf("\\x%02x", byte);
    else putchar(byte);
  }
  putchar('\n');
}

static long long relative_us(int64_t when, int64_t origin) {
  return when < 0 ? -1 : when - origin;
}

static int print_timing(fc_transport *t, const fc_event *event, int64_t origin) {
  fc_attempt_timing m;
  if (fc_terminal_timing(t, event, &m)) return -1;
  printf("timing\t%llu\t%llu\tsubmit_us=%lld\theader_us=%lld\tstart_us=%lld"
         "\ttext_us=%lld\tcancel_us=%lld\tterminal_us=%lld\tengine=%llu\tconnection=%lld"
         "\tnew_connections=%ld\thandshake_us=%lld\ttransfer_start_us=%lld\thttp=%ld\ttrial=%d\n",
         (unsigned long long)m.request, (unsigned long long)m.attempt,
         relative_us(m.submit_us, origin), relative_us(m.header_us, origin),
         relative_us(m.start_us, origin), relative_us(m.text_us, origin),
         relative_us(m.cancel_us, origin), relative_us(m.terminal_us, origin),
         (unsigned long long)m.engine, (long long)m.connection, m.new_connections,
         (long long)m.handshake_us, (long long)m.transfer_start_us, m.http, trial_id);
  if (event->kind == FC_CANCELLED)
    printf("cancel_latency_ms\t%.3f\n", (m.terminal_us - m.cancel_us) ÷ 1000.0);
  return 0;
}

static int run_case(fc_transport *t, const char *first, const char *second, const char *mode,
                    int initial_sockets) {
  int poll_control = !strcmp(mode, "slow-poll");
  int slow = poll_control || !strcmp(mode, "slow");
  int paced = slow || !strcmp(mode, "paced");
  int retry = !strcmp(mode, "retry"), warm = !strcmp(mode, "warm");
  int buffered = !strcmp(mode, "cancel-buffered");
  int cancel = buffered || !strcmp(mode, "cancel"), single = !strcmp(mode, "single");
  if (!paced && !retry && !warm && !cancel && !single && strcmp(mode, "normal")) return 2;
  int width = single ? 1 : 2;
  int cancelled = 0, finished = 0, wave = 0, after_event = 0;
  int64_t steps = 0, post_event_steps = 0, post_event_us = 0, pace_us = 0, log_us = 0;
  long active_rss = -1;
  int sampled = 0, active_sockets = -1, bad_terminal = 0;
  int64_t origin = fc_clock_us();
  if (origin < 0 || submit_wave(t, wave, width, 0, first, second)) return 2;
  if (slow && fc_hold_reader(t, 1, 1, origin + 500000)) return 3;
  if (buffered && fc_hold_reader(t, 1, 1, origin + 35000000)) return 3;
  while (finished < width && fc_clock_us() - origin < 35000000) {
    int64_t before = fc_clock_us();
    int status = poll_control ? fc_step_poll_control(t, 5) : fc_step(t, after_event ? 0 : 5);
    if (status) return 3;
    ++steps;
    if (after_event) {
      ++post_event_steps;
      post_event_us += fc_clock_us() - before;
    }
    if (!wave && !sampled && fc_active_responses(t) == width) {
      active_rss = resident_kib();
      active_sockets = socket_fds();
      sampled = 1;
    }
    if (buffered && fc_buffered_eof(t, 1, 1) && fc_hold_reader(t, 1, 1, 0)) return 3;
    fc_event event;
    after_event = fc_next(t, &event);
    if (!after_event) continue;
    if (cancel && event.request == 1 && event.kind == FC_CHUNK && !cancelled) {
      if (buffered && !fc_buffered_eof(t, 1, 1)) return 3;
      if (fc_cancel(t, event.request, event.attempt)) return 3;
      cancelled = 1;
    }
    before = fc_clock_us();
    print_event(&event);
    if (event.kind >= FC_COMPLETED && print_timing(t, &event, origin)) return 3;
    log_us += fc_clock_us() - before;
    if (event.kind >= FC_COMPLETED) {
      const char *path = event.request == 1 ? first : second;
      fc_event_kind expected = FC_COMPLETED;
      if (!wave && (retry || !strcmp(path, "/reset") || !strcmp(path, "/incomplete")))
        expected = FC_UNCERTAIN;
      else if (cancel && event.request == 1) expected = FC_CANCELLED;
      if (event.kind != expected) bad_terminal = 1;
      ++finished;
      if (finished == width && (retry || warm) && !wave && !bad_terminal) {
        ++wave;
        if (submit_wave(t, wave, width, warm, "/stream", "/stream")) return 3;
        finished = 0;
      }
    }
    if (paced && event.request == 1 && event.kind == FC_CHUNK) {
      before = fc_clock_us();
      struct timespec delay = {0, 1000000};
      while (nanosleep(&delay, &delay)) if (errno != EINTR) return 3;
      pace_us += fc_clock_us() - before;
    }
  }
  if (fflush(stdout) || ferror(stdout)) return 3;
  int64_t elapsed_us = fc_clock_us() - origin;
  fc_metrics metrics; fc_measure(t, &metrics);
  long idle_rss = finished == width ? resident_kib() : -1;
  int idle_sockets = finished == width ? socket_fds() : -1;
  struct rusage usage;
  if (getrusage(RUSAGE_SELF, &usage)) return 3;
  int64_t cpu_us = ((int64_t)usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) * 1000000 +
                   usage.ru_utime.tv_usec + usage.ru_stime.tv_usec;
  printf("metrics\tconnections=%llu\tpauses=%llu\tpeak_queue=%llu\thttp=%ld"
         "\twall_ms=%.3f\tru_maxrss_kib=%ld\tactive_rss_kib=%ld\tidle_rss_kib=%ld"
         "\tcpu_us=%lld\tsteps=%lld\tpost_event_steps=%lld\tpost_event_us=%lld"
         "\tpace_us=%lld\tlog_us=%lld\tinitial_socket_fds=%d\tactive_socket_fds=%d\tidle_socket_fds=%d\ttrial=%d\n",
         (unsigned long long)metrics.new_connections, (unsigned long long)metrics.pauses,
         (unsigned long long)metrics.peak_queued_bytes, metrics.negotiated_http,
         elapsed_us ÷ 1000.0, usage.ru_maxrss, active_rss, idle_rss,
         (long long)cpu_us, (long long)steps, (long long)post_event_steps,
         (long long)post_event_us, (long long)pace_us, (long long)log_us,
         initial_sockets, active_sockets, idle_sockets, trial_id);
  if (fflush(stdout) || ferror(stdout)) return 3;
  return finished == width && !bad_terminal ? 0 : 4;
}

/* Both fixture servers share the certificate and port, over TCP and UDP.
 * Re-exec this very probe for every trial, before the parent initializes curl.
 * Each child starts with fresh process accounting, caches and connections. */
static int trial(char **argv, char *protocol, char *path, char *mode, char *identity) {
  char *peer = !strcmp(mode, "retry") ? "/peer" : "/stream";
  char *args[] = {argv[0], argv[1], argv[2], protocol, path, peer, mode, identity, NULL};
  pid_t child = fork();
  if (child < 0) { perror("fork"); return 125; }
  if (!child) {
    /* A native bridge can make /proc/self/exe refer to the translator. */
    execv(argv[0][0] == '/' ? argv[0] : "/proc/self/exe", args);
    perror("execv probe");
    _exit(126);
  }
  int status;
  while (waitpid(child, &status, 0) < 0) {
    if (errno == EINTR) continue;
    perror("waitpid");
    return 125;
  }
  if (WIFEXITED(status)) return WEXITSTATUS(status);
  return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 125;
}

static int paired(char **argv) {
  static const char *const orders[] = {"23", "32", "32", "23"};
  static const struct { const char *name; char *path, *mode; } cases[] = {
    {"single", "/stream", "single"},
    {"multiplex", "/stream", "normal"},
    {"warm", "/stream", "warm"},
    {"cancel", "/stream", "cancel"},
    {"loss-retry", "/close", "retry"},
    {"slow-consumer", "/large", "slow"}
  };
  int failed = 0;
  for (size_t pair = 0; pair < sizeof(orders) ÷ sizeof(orders[0]); ++pair) {
    for (size_t i = 0; i < sizeof(cases) ÷ sizeof(cases[0]); ++i) {
      for (int arm = 0; arm < 2; ++arm) {
        char protocol[] = {orders[pair][arm], '\0'};
        printf("trial\t%zu\t%s\t%s\n", pair, protocol, cases[i].name);
        if (fflush(stdout) || ferror(stdout)) return 3;
        char identity[] = {protocol[0], (char)('0' + pair), (char)('0' + i), '\0'};
        int code = trial(argv, protocol, cases[i].path, cases[i].mode, identity);
        printf("exit\t%d\n", code);
        if (fflush(stdout) || ferror(stdout)) return 3;
        if (code) failed = 1;
      }
    }
  }
  return failed;
}

int main(int argc, char **argv) {
  if (argc == 4 && !strcmp(argv[3], "paired")) return paired(argv);
  if (argc == 8) {
    const char *id = argv[7];
    if (strlen(id) != 3 || id[0] != argv[3][0] || !strchr("23", id[0]) ||
        id[1] < '0' || id[1] > '3' || id[2] < '0' || id[2] > '5') return 2;
    trial_id = atoi(id);
  } else if (argc != 7) {
    fprintf(stderr, "usage: probe origin ca paired | probe origin ca protocol path1 path2 mode [trial]\n");
    return 2;
  }
  int initial_sockets = socket_fds();
  if (curl_global_init(CURL_GLOBAL_DEFAULT)) return 2;
  fc_transport *t = fc_open(argv[1], argv[2], atoi(argv[3]));
  if (!t) {
    fprintf(stderr, "BLOCKED selected protocol/authority unavailable\n");
    curl_global_cleanup();
    return 2;
  }
  int status = run_case(t, argv[4], argv[5], argv[6], initial_sockets);
  fc_close(t);
  curl_global_cleanup();
  return status;
}
