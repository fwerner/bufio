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


// A flush which fails after writing a part of the buffer must not write this
// part again once the cause of the error has been removed.
int main(void)
{
  const char filename[] = "test_bufio_partial_flush_error.dat";
  alarm(20);  // fail fast (SIGALRM) instead of hanging
  signal(SIGXFSZ, SIG_IGN);  // writes fail with EFBIG instead
  struct rlimit original;
  assert(getrlimit(RLIMIT_FSIZE, &original) == 0);

  // Position-dependent pattern to detect repeated or skipped data
  for (unsigned int i = 0; i < sizeof data / sizeof i; i++)
    memcpy(data + i * sizeof i, &i, sizeof i);

  bufio_stream *so = bufio_open(filename, "w", 0, sizeof data, "bufio_test_partial_flush_error");
  assert(so != NULL);

  // Only a part of the buffer fits
  assert(bufio_write(so, data, 1600) == 1600);
  limit_file_size(1000);
  assert(bufio_flush(so) == -1 && bufio_status(so) == BUFIO_EPIPE);
  assert(read_file(filename) == 1000);

  // Data buffered now must follow the unwritten rest
  assert(bufio_write(so, data + 1600, 800) == 800);

  limit_file_size(original.rlim_cur);
  assert(bufio_flush(so) == 0);
  assert(read_file(filename) == sizeof data);
  assert(memcmp(received, data, sizeof data) == 0);

  // Nothing is left to be written
  assert(bufio_close(so) == 0);
  assert(read_file(filename) == sizeof data);

  assert(unlink(filename) == 0);

  return 0;
}
