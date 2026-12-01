#ifdef __linux__
#define _DEFAULT_SOURCE
#define _BSD_SOURCE
#define _POSIX_C_SOURCE 200809L
#else
#undef _POSIX_C_SOURCE
#endif

#include <fcntl.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <stdlib.h>
#include <unistd.h>

#include "bufio.h"
#include "test.h"


// If accepting a connection fails, the listening socket must stay open and
// owned by the stream: closing its descriptor early would let bufio_close
// close an unrelated file which reused the descriptor.
int main(void)
{
  const char testname[] = "bufio_test_tcp_accept_error";
  alarm(10);  // fail fast (SIGALRM) instead of hanging

  char address[64];
  int port = test_free_loopback_port();
  snprintf(address, sizeof address, "tcp://serve/%d/127.0.0.1", port);
  bufio_stream *input = bufio_open(address, "r", 1000, 0, testname);
  assert(input != NULL);
  int listen_fd = bufio_fileno(input);

  FORK_CHILD
    snprintf(address, sizeof address, "tcp://connect/%d/127.0.0.1", port);
    bufio_stream *output = bufio_open(address, "w", 5000, 0, testname);
    assert(output != NULL);
    bufio_close(output);
  FORK_PARENT
    // Leave no file descriptor for the connection
    struct rlimit original, limited;
    assert(getrlimit(RLIMIT_NOFILE, &original) == 0);
    int next_fd = dup(listen_fd);
    assert(next_fd != -1 && close(next_fd) == 0);
    limited = original;
    limited.rlim_cur = next_fd;
    assert(setrlimit(RLIMIT_NOFILE, &limited) == 0);

    assert(bufio_wait(input, 5000) == -1);
    int input_status = bufio_status(input);
    assert(setrlimit(RLIMIT_NOFILE, &original) == 0);

    assert(input_status == BUFIO_EPIPE);
    assert(bufio_type(input) == BUFIO_LISTEN_SOCKET);
    assert(bufio_fileno(input) == listen_fd);
    assert(fcntl(listen_fd, F_GETFD) != -1);

    assert(bufio_close(input) == 0);
    assert(fcntl(listen_fd, F_GETFD) == -1);
  FORK_JOIN
  return 0;
}
