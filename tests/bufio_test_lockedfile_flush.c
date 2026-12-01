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


// Flushing data which has only been buffered must respect a lock held by
// another process.
int main(void)
{
  const char filename[] = "test_bufio_lockedfile_flush.dat";
  char c = 0, buf[8];
  alarm(10);  // fail fast (SIGALRM) instead of hanging

  bufio_stream *so = bufio_open("lockedfile://test_bufio_lockedfile_flush.dat", "w", 0, 16, NULL);
  assert(so != NULL);
  bufio_timeout(so, 100);

  int locked[2], done[2];
  assert(pipe(locked) == 0);
  assert(pipe(done) == 0);

  FORK_CHILD
    // Hold a lock until the parent is done (or has exited)
    assert(close(done[1]) == 0);
    struct flock f;
    memset(&f, 0, sizeof f);
    f.l_type = F_WRLCK;
    f.l_whence = SEEK_SET;
    int fd = open(filename, O_RDWR);
    assert(fd != -1);
    assert(fcntl(fd, F_SETLK, &f) == 0);
    assert(write(locked[1], &c, 1) == 1);
    assert(read(done[0], &c, 1) == 1);
  FORK_PARENT
    assert(close(locked[1]) == 0);
    assert(read(locked[0], &c, 1) == 1);

    assert(bufio_write(so, "0123", 4) == 4);  // buffered
    assert(bufio_flush(so) == -1 && bufio_status(so) == BUFIO_TIMEDOUT);

    // Nothing has been written
    struct stat st;
    assert(fstat(bufio_fileno(so), &st) == 0 && st.st_size == 0);

    assert(write(done[1], &c, 1) == 1);
  FORK_JOIN

  // The lock is gone: data is written once and the lock released
  assert(bufio_flush(so) == 0);
  FORK_CHILD
    struct flock f;
    memset(&f, 0, sizeof f);
    f.l_type = F_WRLCK;
    f.l_whence = SEEK_SET;
    int fd = open(filename, O_RDWR);
    assert(fd != -1);
    assert(fcntl(fd, F_GETLK, &f) == 0 && f.l_type == F_UNLCK);
    assert(read(fd, buf, sizeof buf) == 4 && memcmp(buf, "0123", 4) == 0);
  FORK_PARENT
  FORK_JOIN

  // Clean up
  assert(bufio_close(so) == 0);
  assert(unlink(filename) == 0);
  return 0;
}
