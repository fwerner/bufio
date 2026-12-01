#ifdef __linux__
#define _DEFAULT_SOURCE
#define _BSD_SOURCE
#define _POSIX_C_SOURCE 200809L
#else
#undef _POSIX_C_SOURCE
#endif

#include <fcntl.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <stdlib.h>
#include <unistd.h>

#include "bufio.h"
#include "test.h"


// The write lock must be released completely after more than 2 GiB have been
// written while holding it.
int main(void)
{
  const char filename[] = "test_bufio_lockedfile_offset.dat";
  char buf[16] = {0};
  alarm(10);  // fail fast (SIGALRM) instead of hanging

  bufio_stream *so = bufio_open("lockedfile://test_bufio_lockedfile_offset.dat", "w", 0, 8, NULL);
  assert(so != NULL);
  assert(bufio_write(so, buf, 16) == 16);  // unbuffered, acquires lock

  // Pretend to write 3 GiB
  const off_t size = (off_t) 3 << 30;
  assert(lseek(bufio_fileno(so), size, SEEK_CUR) == size + 16);
  so->write_lock_offset += size;

  assert(bufio_flush(so) == 0);

  // Locks are held per process, so check from another one
  FORK_CHILD
    struct flock f;
    memset(&f, 0, sizeof f);
    f.l_type = F_WRLCK;
    f.l_whence = SEEK_SET;
    int fd = open(filename, O_RDWR);
    assert(fd != -1);
    assert(fcntl(fd, F_GETLK, &f) == 0);
    assert(f.l_type == F_UNLCK);
  FORK_PARENT
  FORK_JOIN

  // Clean up
  assert(bufio_close(so) == 0);
  assert(unlink(filename) == 0);
  return 0;
}
