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


// A flush which times out after writing a part of the buffer must not write
// this part again: each further flush continues where the last one stopped.
int main(void)
{
  alarm(20);  // fail fast (SIGALRM) instead of hanging

  // Position-dependent pattern to detect repeated or skipped data
  for (unsigned int i = 0; i < sizeof data / sizeof i; i++)
    memcpy(data + i * sizeof i, &i, sizeof i);

  int p[2];
  assert(pipe(p) == 0);
  assert(fcntl(p[0], F_SETFL, O_NONBLOCK) == 0);
  assert(dup2(p[1], STDOUT_FILENO) == STDOUT_FILENO);

  bufio_stream *so = bufio_open("-", "w", 100, sizeof data, "bufio_test_partial_flush");
  assert(so != NULL);
  bufio_timeout(so, 10);

  // The pipe takes only a part of the buffer
  const size_t first = 1500000;
  assert(bufio_write(so, data, first) == first);
  assert(bufio_flush(so) == -1 && bufio_status(so) == BUFIO_TIMEDOUT);
  size_t offset = drain(p[0], 0);
  assert(offset > 0 && offset < first);

  // Data buffered now must follow the unwritten rest
  assert(bufio_write(so, data + first, sizeof data - first) == sizeof data - first);

  // The peer takes less than the buffer per attempt, so progress must add up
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

  return 0;
}
