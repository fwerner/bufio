#ifdef __linux__
#define _DEFAULT_SOURCE
#define _BSD_SOURCE
#define _POSIX_C_SOURCE 200809L
#else
#undef _POSIX_C_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "bufio.h"
#include "test.h"


// Replaces poll(2) in the (statically linked) library, as neither errors nor
// spurious wakeups can be provoked reliably and portably
static int fake_errno;     // != 0: poll fails
static short fake_events;  // Reported by poll; 0: timeout
static int spurious;       // Number of initial calls reporting POLLIN without data
static int data_fd;        // != -1: write one byte to this fd before reporting POLLIN
static int num_calls, last_timeout;

static void fake_poll(int error, short events, int num_spurious, int fd)
{
  fake_errno = error;
  fake_events = events;
  spurious = num_spurious;
  data_fd = fd;
  num_calls = 0;
}


static void sleep_20ms(void)
{
  struct timespec ts = { 0, 20 * 1000000L };
  nanosleep(&ts, NULL);
}


int poll(struct pollfd fds[], nfds_t nfds, int timeout)
{
  assert(nfds == 1);
  num_calls++;
  last_timeout = timeout;

  if (fake_errno != 0) {
    errno = fake_errno;
    return -1;
  }

  if (num_calls <= spurious) {
    sleep_20ms();
    fds[0].revents = POLLIN;
    return 1;
  }

  if (data_fd != -1)
    assert(write(data_fd, "x", 1) == 1);

  fds[0].revents = fake_events;
  return fake_events != 0;
}


static double now_ms(void)
{
  struct timespec ts;
  assert(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
  return 1e3 * ts.tv_sec + 1e-6 * ts.tv_nsec;
}


static int in_fds[2], out_fds[2];
static char data[1 << 20];

// Every function has to set the status if poll did not report the requested event
static void check_status(bufio_stream *si, bufio_stream *so, bufio_stream *serve, int status)
{
  char c;

  // The direct write fills the pipe...
  bufio_clear_status(so);
  assert(bufio_write(so, data, sizeof data) < sizeof data);
  assert(so->status == status);

  // ...hence neither flush nor scattered write make any progress
  bufio_clear_status(so);
  assert(bufio_write(so, data, 8) == 8);
  assert(bufio_flush(so) == -1 && so->status == status);

  bufio_clear_status(so);
  assert(bufio_write(so, data, 256) == 0 && so->status == status);

  bufio_clear_status(si);
  assert(bufio_read(si, &c, 1) == 0 && si->status == status);

  int rc = (status == BUFIO_TIMEDOUT) ? 0 : -1;
  bufio_clear_status(si);
  assert(bufio_wait(si, 1000) == rc && si->status == status);

  if (fake_events == 0) {  // Any event is left to accept
    bufio_clear_status(serve);
    assert(bufio_wait(serve, 1000) == rc && serve->status == status);
  }

  assert(num_calls >= 5);

  // Empty the pipe and the output buffer for the next check
  while (read(out_fds[0], data, sizeof data) > 0);
  assert(bufio_flush(so) == 0);
  assert(read(out_fds[0], data, sizeof data) == 8);
}


// A wakeup without data must not end bufio_wait before the timeout expired
static void check_spurious_wakeups(bufio_stream *si)
{
  char c;

  // Infinite timeout
  fake_poll(0, POLLIN, 2, in_fds[1]);
  assert(bufio_wait(si, -1) == 1);
  assert(num_calls == 3 && last_timeout == -1);
  assert(bufio_read(si, &c, 1) == 1 && c == 'x');

  // Continues with the rest of the timeout
  fake_poll(0, POLLIN, 1, in_fds[1]);
  assert(bufio_wait(si, 5000) == 1);
  assert(num_calls == 2 && last_timeout > 0 && last_timeout <= 4980);
  assert(bufio_read(si, &c, 1) == 1 && c == 'x');

  // Wakeups do not prolong the timeout either (tolerance: deadlines are
  // rounded to ms)
  fake_poll(0, POLLIN, 1000, -1);
  bufio_clear_status(si);
  double start = now_ms();
  assert(bufio_wait(si, 200) == 0 && bufio_status(si) == BUFIO_TIMEDOUT);
  assert(now_ms() - start >= 199);
  assert(num_calls > 1 && num_calls <= 10);

  // Never polls for a timeout of 0
  fake_poll(0, POLLIN, 1000, -1);
  bufio_clear_status(si);
  assert(bufio_wait(si, 0) == 0 && bufio_status(si) == BUFIO_TIMEDOUT);
  assert(num_calls == 0);
}


int main(void)
{
  const char testname[] = "bufio_test_poll";
  alarm(20);  // fail fast (SIGALRM) instead of hanging

  assert(pipe(in_fds) == 0 && pipe(out_fds) == 0);
  assert(dup2(in_fds[0], STDIN_FILENO) == STDIN_FILENO);
  assert(dup2(out_fds[1], STDOUT_FILENO) == STDOUT_FILENO);
  assert(fcntl(out_fds[0], F_SETFL, O_NONBLOCK) == 0);

  bufio_stream *si = bufio_open("-", "r", 0, 256, testname);
  bufio_stream *so = bufio_open("-", "w", 0, 256, testname);
  assert(si != NULL && so != NULL);

  char address[64];
  snprintf(address, sizeof(address), "tcp://serve/%d/127.0.0.1", test_free_loopback_port());
  bufio_stream *serve = bufio_open(address, "r", 1000, 0, testname);
  assert(serve != NULL);

  fake_poll(EINVAL, 0, 0, -1);
  check_status(si, so, serve, -EINVAL);

  fake_poll(0, 0, 0, -1);
  check_status(si, so, serve, BUFIO_TIMEDOUT);

  fake_poll(0, POLLHUP, 0, -1);
  check_status(si, so, serve, BUFIO_EPIPE);

  fake_poll(0, POLLERR, 0, -1);
  check_status(si, so, serve, -EIO);

  fake_poll(0, POLLNVAL, 0, -1);
  check_status(si, so, serve, -EIO);

  check_spurious_wakeups(si);

  assert(bufio_close(serve) == 0);
  assert(bufio_close(so) == 0);
  assert(bufio_close(si) == 0);

  return 0;
}
