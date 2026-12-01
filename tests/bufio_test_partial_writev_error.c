#ifdef __linux__
#define _DEFAULT_SOURCE
#define _BSD_SOURCE
#define _POSIX_C_SOURCE 200809L
#else
#undef _POSIX_C_SOURCE
#endif

#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "bufio.h"
#include "test.h"


static char data[2400];
static char received[2 * sizeof data];

// Limits the size of files; stands in for a full disk
static void limit_file_size(rlim_t size)
{
  struct rlimit limit;
  assert(getrlimit(RLIMIT_FSIZE, &limit) == 0);
  limit.rlim_cur = size;
  assert(setrlimit(RLIMIT_FSIZE, &limit) == 0);
}


static size_t read_file(const char *filename)
{
  int fd = open(filename, O_RDONLY);
  assert(fd != -1);
  size_t offset = 0;
  ssize_t n;
  while ((n = read(fd, received + offset, sizeof received - offset)) > 0)
    offset += n;
  assert(close(fd) == 0);
  return offset;
}


// Performs a scattered write of 1600 buffered and 800 new bytes which fails
// after limit bytes, and continues after the limit has been removed
static void check_write(rlim_t limit, rlim_t original, size_t expected)
{
  const char filename[] = "test_bufio_partial_writev_error.dat";
  bufio_stream *so = bufio_open(filename, "w", 0, 1600, "bufio_test_partial_writev_error");
  assert(so != NULL);

  assert(bufio_write(so, data, 1600) == 1600);
  limit_file_size(limit);
  assert(bufio_write(so, data + 1600, 800) == expected);
  assert(bufio_status(so) == BUFIO_EPIPE);
  assert(read_file(filename) == limit);

  limit_file_size(original);
  assert(bufio_write(so, data + 1600 + expected, 800 - expected) == 800 - expected);
  assert(bufio_flush(so) == 0);
  assert(read_file(filename) == sizeof data);
  assert(memcmp(received, data, sizeof data) == 0);

  // Nothing is left to be written
  assert(bufio_close(so) == 0);
  assert(read_file(filename) == sizeof data);

  assert(unlink(filename) == 0);
}


// A scattered write (buffer and new data) which fails must not write any of it
// again once the cause of the error has been removed.
int main(void)
{
  alarm(20);  // fail fast (SIGALRM) instead of hanging
  signal(SIGXFSZ, SIG_IGN);  // writes fail with EFBIG instead
  struct rlimit original;
  assert(getrlimit(RLIMIT_FSIZE, &original) == 0);

  // Position-dependent pattern to detect repeated or skipped data
  for (unsigned int i = 0; i < sizeof data / sizeof i; i++)
    memcpy(data + i * sizeof i, &i, sizeof i);

  // Error after the buffer has been written, within the new data
  check_write(2000, original.rlim_cur, 400);

  // Error within the buffer
  check_write(1000, original.rlim_cur, 0);

  return 0;
}
