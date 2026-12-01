#ifdef __linux__
#define _DEFAULT_SOURCE
#define _BSD_SOURCE
#define _POSIX_C_SOURCE 200809L
#else
#undef _POSIX_C_SOURCE
#endif

#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <stdlib.h>
#include <unistd.h>

#include "bufio.h"
#include "test.h"


// bufio_wait must release its read lock completely, including the region of
// the data it has read.
int main(void)
{
  const char filename[] = "test_bufio_lockedfile_wait.dat";
  alarm(10);  // fail fast (SIGALRM) instead of hanging

  int fd = open(filename, O_RDWR | O_CREAT | O_TRUNC, S_IRUSR | S_IWUSR);
  assert(fd != -1);
  assert(write(fd, "0123456789abcdef", 16) == 16);
  assert(close(fd) == 0);

  bufio_stream *si = bufio_open("lockedfile://test_bufio_lockedfile_wait.dat", "r", 0, 16, NULL);
  assert(si != NULL);
  assert(bufio_wait(si, 0) == 1);

  // Locks are held per process, so check from another one
  FORK_CHILD
    struct flock f;
    memset(&f, 0, sizeof f);
    f.l_type = F_WRLCK;
    f.l_whence = SEEK_SET;
    assert((fd = open(filename, O_RDWR)) != -1);
    assert(fcntl(fd, F_GETLK, &f) == 0);
    assert(f.l_type == F_UNLCK);
  FORK_PARENT
  FORK_JOIN

  // Clean up
  assert(bufio_close(si) == 0);
  assert(unlink(filename) == 0);
  return 0;
}
