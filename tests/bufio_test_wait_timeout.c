#ifdef __linux__
#define _DEFAULT_SOURCE
#define _BSD_SOURCE
#define _POSIX_C_SOURCE 200809L
#else
#undef _POSIX_C_SOURCE
#endif

#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "bufio.h"
#include "test.h"


// bufio_wait must set BUFIO_TIMEDOUT itself if no data is present. The status
// is cleared before each call (or left at a different value on purpose), as a
// status left over from a previous operation would hide a missing update.
static void assert_wait_times_out(bufio_stream *s, int timeout)
{
  assert(bufio_clear_status(s) == BUFIO_OKAY);
  assert(bufio_wait(s, timeout) == 0);
  assert(bufio_status(s) == BUFIO_TIMEDOUT);
}


int main(void)
{
  const char testname[] = "bufio_test_wait_timeout";
  const char fname[] = "test_bufio_wait_timeout.fifo";
  alarm(10);  // fail fast (SIGALRM) instead of hanging

  // Anonymous pipe: empty, writer attached
  int p[2];
  assert(pipe(p) == 0);
  assert(dup2(p[0], STDIN_FILENO) == STDIN_FILENO);
  bufio_stream *si = bufio_open("-", "r", 100, 256, testname);
  assert(si != NULL);
  assert_wait_times_out(si, 0);
  assert_wait_times_out(si, 50);

  // Data and hangup are still reported
  assert(write(p[1], "x", 1) == 1);
  assert(bufio_wait(si, 0) == 1);
  char c;
  assert(bufio_read(si, &c, 1) == 1 && c == 'x');
  assert_wait_times_out(si, 0);
  assert(close(p[1]) == 0);
  assert(bufio_wait(si, 0) == -1 && bufio_status(si) == BUFIO_EPIPE);
  assert(bufio_close(si) == 0);
  assert(close(p[0]) == 0);

  // Named pipe: EOF without a writer must not stick once a writer attaches
  unlink(fname);
  assert(mkfifo(fname, S_IRUSR | S_IWUSR) == 0);
  si = bufio_open(fname, "r", 1000, 256, testname);
  assert(si != NULL);
  assert(bufio_wait(si, 0) == 0 && bufio_status(si) == BUFIO_EOF);
  bufio_stream *so = bufio_open(fname, "w", 1000, 256, testname);
  assert(so != NULL);
  assert(bufio_wait(si, 0) == 0 && bufio_status(si) == BUFIO_TIMEDOUT);
  assert_wait_times_out(si, 0);
  assert(bufio_close(so) == 0);
  assert(bufio_close(si) == 0);
  assert(unlink(fname) == 0);

  // Serving socket: no client yet
  char address[64];
  snprintf(address, sizeof(address), "tcp://serve/%d/127.0.0.1", test_free_loopback_port());
  si = bufio_open(address, "r", 1000, 0, testname);
  assert(si != NULL);
  assert_wait_times_out(si, 0);
  assert_wait_times_out(si, 50);
  assert(bufio_type(si) == BUFIO_LISTEN_SOCKET);
  assert(bufio_close(si) == 0);

  return 0;
}
