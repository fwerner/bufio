#ifdef __linux__
#define _DEFAULT_SOURCE
#define _BSD_SOURCE
#define _POSIX_C_SOURCE 200809L
#else
#undef _POSIX_C_SOURCE
#endif

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "bufio.h"
#include "test.h"


// Exceeds the capacity of a pipe (64 KiB, or 1 MiB on Linux with 64 KiB pages)
static char data[2000000];
static char received[sizeof data];

// Reads all that has arrived and compares it with the data expected at offset.
// Returns the offset of the next byte.
static size_t drain(int fd, size_t offset)
{
  ssize_t n;
  while ((n = read(fd, received, sizeof received)) > 0) {
    assert((size_t) n <= sizeof data - offset);
    assert(memcmp(received, data + offset, n) == 0);
    offset += n;
  }
  return offset;
}


// Writes all data through a stalling pipe, starting with buffered bytes in a
// buffer of size bufsize, so that the next write takes the writev path
static void check_write(int bufsize, size_t buffered)
{
  int p[2];
  assert(pipe(p) == 0);
  assert(fcntl(p[0], F_SETFL, O_NONBLOCK) == 0);
  assert(dup2(p[1], STDOUT_FILENO) == STDOUT_FILENO);

  bufio_stream *so = bufio_open("-", "w", 100, bufsize, "bufio_test_partial_writev");
  assert(so != NULL);
  bufio_timeout(so, 10);

  assert(bufio_write(so, data, buffered) == buffered);

  // Retry with the data not accepted so far, as reported by the return value
  size_t written = buffered, offset = 0;
  int num_timeouts = 0;
  while (written < sizeof data) {
    size_t n = bufio_write(so, data + written, sizeof data - written);
    if (n < sizeof data - written) {
      assert(bufio_status(so) == BUFIO_TIMEDOUT);
      num_timeouts++;
    }
    written += n;

    size_t previous = offset;
    offset = drain(p[0], offset);
    assert(offset > previous || written == sizeof data);
  }
  assert(num_timeouts > 0);

  while (bufio_flush(so) == -1) {
    assert(bufio_status(so) == BUFIO_TIMEDOUT);
    size_t previous = offset;
    offset = drain(p[0], offset);
    assert(offset > previous);
  }
  offset = drain(p[0], offset);
  assert(offset == sizeof data);

  // Nothing is left to be written
  assert(bufio_close(so) == 0);
  assert(drain(p[0], offset) == sizeof data);

  assert(close(p[0]) == 0);
  assert(close(p[1]) == 0);
}


// A scattered write (buffer and new data) which times out must not write any
// of it again.
int main(void)
{
  alarm(20);  // fail fast (SIGALRM) instead of hanging

  // Position-dependent pattern to detect repeated or skipped data
  for (unsigned int i = 0; i < sizeof data / sizeof i; i++)
    memcpy(data + i * sizeof i, &i, sizeof i);

  // Timeout after the buffer has been written, within the new data
  check_write(4096, 1000);

  // Timeout within the buffer
  check_write(1500000, 1200000);

  return 0;
}
