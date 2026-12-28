#define _POSIX_C_SOURCE 200809L
#include "transport.h"
#include <curl/curl.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/resource.h>

static long resident_kib(void) {
  FILE *status = fopen("/proc/self/status", "r");
  if (!status) return -1;
  char line[256]; long value = -1;
  while (fgets(line, sizeof(line), status)) if (sscanf(line, "VmRSS: %ld kB", &value) == 1) break;
  fclose(status); return value;
}

static int submit_wave(fc_transport *t, int wave, int width, const char *first, const char *second) {
  for (int request = 1; request <= width; ++request) {
    int attempt = request + 2 * wave;
    char payload[96];
    int length = snprintf(payload, sizeof(payload), "{\"prompt\":\"%s\",\"attempt\":%d}",
                          request == 1 ? "alpha" : "beta", attempt);
    if (length < 0 || (size_t)length >= sizeof(payload) ||
        fc_submit(t, request, attempt, request == 1 ? first : second, payload, (size_t)length))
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
         "\tnew_connections=%ld\thandshake_us=%lld\ttransfer_start_us=%lld\thttp=%ld\n",
         (unsigned long long)m.request, (unsigned long long)m.attempt,
         relative_us(m.submit_us, origin), relative_us(m.header_us, origin),
         relative_us(m.start_us, origin), relative_us(m.text_us, origin),
         relative_us(m.cancel_us, origin), relative_us(m.terminal_us, origin),
         (unsigned long long)m.engine, (long long)m.connection, m.new_connections,
         (long long)m.handshake_us, (long long)m.transfer_start_us, m.http);
  if (event->kind == FC_CANCELLED)
    printf("cancel_latency_ms\t%.3f\n", (m.terminal_us - m.cancel_us) ÷ 1000.0);
  return 0;
}

static int run_case(fc_transport *t, const char *first, const char *second, const char *mode) {
  int poll_control = !strcmp(mode, "slow-poll");
  int slow = poll_control || !strcmp(mode, "slow");
  int paced = slow || !strcmp(mode, "paced");
  int retry = !strcmp(mode, "retry"), warm = !strcmp(mode, "warm");
  int cancel = !strcmp(mode, "cancel"), single = !strcmp(mode, "single");
  if (!paced && !retry && !warm && !cancel && !single && strcmp(mode, "normal")) return 2;
  int width = single ? 1 : 2;
  int cancelled = 0, finished = 0, wave = 0, after_event = 0;
  int64_t steps = 0, post_event_steps = 0, post_event_us = 0, pace_us = 0, log_us = 0;
  long active_rss = -1;
  int64_t origin = fc_clock_us();
  if (origin < 0 || submit_wave(t, wave, width, first, second)) return 2;
  if (slow && fc_hold_reader(t, 1, 1, origin + 500000)) return 3;
  while (finished < width && fc_clock_us() - origin < 35000000) {
    int64_t before = fc_clock_us();
    int status = poll_control ? fc_step_poll_control(t, 5) : fc_step(t, after_event ? 0 : 5);
    if (status) return 3;
    ++steps;
    if (after_event) {
      ++post_event_steps;
      post_event_us += fc_clock_us() - before;
    }
    if (!wave && active_rss < 0 && fc_active_responses(t) == width) active_rss = resident_kib();
    fc_event event;
    after_event = fc_next(t, &event);
    if (!after_event) continue;
    if (cancel && event.request == 1 && event.kind == FC_CHUNK && !cancelled) {
      if (fc_cancel(t, event.request, event.attempt)) return 3;
      cancelled = 1;
    }
    before = fc_clock_us();
    print_event(&event);
    if (event.kind >= FC_COMPLETED && print_timing(t, &event, origin)) return 3;
    log_us += fc_clock_us() - before;
    if (event.kind >= FC_COMPLETED) {
      if (!wave && ((retry && event.kind != FC_UNCERTAIN) || (warm && event.kind != FC_COMPLETED)))
        return 3;
      ++finished;
      if (finished == width && (retry || warm) && !wave) {
        ++wave;
        if (submit_wave(t, wave, width, "/stream", "/stream")) return 3;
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
  struct rusage usage;
  if (getrusage(RUSAGE_SELF, &usage)) return 3;
  int64_t cpu_us = ((int64_t)usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) * 1000000 +
                   usage.ru_utime.tv_usec + usage.ru_stime.tv_usec;
  printf("metrics\tconnections=%llu\tpauses=%llu\tpeak_queue=%llu\thttp=%ld"
         "\twall_ms=%.3f\tpeak_rss_kib=%ld\tactive_rss_kib=%ld\tidle_rss_kib=%ld"
         "\tcpu_us=%lld\tsteps=%lld\tpost_event_steps=%lld\tpost_event_us=%lld"
         "\tpace_us=%lld\tlog_us=%lld\n",
         (unsigned long long)metrics.new_connections, (unsigned long long)metrics.pauses,
         (unsigned long long)metrics.peak_queued_bytes, metrics.negotiated_http,
         elapsed_us ÷ 1000.0, usage.ru_maxrss, active_rss, resident_kib(),
         (long long)cpu_us, (long long)steps, (long long)post_event_steps,
         (long long)post_event_us, (long long)pace_us, (long long)log_us);
  if (fflush(stdout) || ferror(stdout)) return 3;
  return finished == width ? 0 : 4;
}

int main(int argc, char **argv) {
  if (argc != 7) { fprintf(stderr, "usage: probe origin ca protocol path1 path2 mode\n"); return 2; }
  if (curl_global_init(CURL_GLOBAL_DEFAULT)) return 2;
  fc_transport *t = fc_open(argv[1], argv[2], atoi(argv[3]));
  if (!t) {
    fprintf(stderr, "BLOCKED selected protocol/authority unavailable\n");
    curl_global_cleanup();
    return 2;
  }
  int status = run_case(t, argv[4], argv[5], argv[6]);
  fc_close(t);
  curl_global_cleanup();
  return status;
}
