/*
 * bufio: buffered I/O for Unix streams
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 *
 * Contact:
 * - main authors: felix.werner@mpi-hd.mpg.de
 * - upstream URL: https://github.com/fwerner/bufio/
 */


/*==> bufio: buffered I/O for Unix streams ===================================//

//==> General information ====================================================//

This library provides a thin buffering layer on top of the unified Unix I/O
model. It connects a TCP stream (as server or client), Unix standard streams,
or files and buffers all I/O operations. An interface very similar to stdio
has been implemented with additional support for polling.

//==> Caveats ================================================================//

No atexit(3) handlers are installed. The user is responsible to take care of
flushing and closing a bufio stream.

//----------------------------------------------------------------------------*/

#ifdef __linux__
#define _DEFAULT_SOURCE
#define _BSD_SOURCE
#define _POSIX_C_SOURCE 200809L
#else
#undef _POSIX_C_SOURCE
#endif

#include "bufio.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>

#ifndef BUFIO_DEBUG
#define BUFIO_DEBUG 0
#endif

#define BUFIO_DEBUG_PRINT_INTERNAL(fmt, ...) \
        do { if (BUFIO_DEBUG) fprintf(stderr, "bufio.c:%d %s: " fmt "%s", \
                                __LINE__, __func__, __VA_ARGS__); } while (0)
        #define debug_print(...) BUFIO_DEBUG_PRINT_INTERNAL(__VA_ARGS__, "\n")


// Thread-specific indicator whether a file locking operation timed out
static __thread volatile sig_atomic_t lock_timeout = 0;

static void lock_timeout_handler(int signo)
{
  assert(signo == SIGALRM);
  lock_timeout = 1;
}


static inline int start_timer(struct itimerval *timer, struct itimerval *otimer,
                              struct sigaction *oact,
                              void (*timeout_handler)(int))
{
  // Replace SIGALRM handler
  struct sigaction act;
  memset(&act, 0, sizeof(act));
  act.sa_handler = timeout_handler;
  act.sa_flags = SA_RESETHAND;
  sigaction(SIGALRM, &act, oact);

  return setitimer(ITIMER_REAL, timer, otimer);
}


static inline void stop_timer(struct itimerval *otimer, struct sigaction *oact)
{
  setitimer(ITIMER_REAL, otimer, NULL);
  sigaction(SIGALRM, oact, NULL);
}


/*
  bufio_lock acquires or releases a lock to a region within the underlying file
  of a stream.

  Parameters
  ----------

  lock_type: F_WRLCK (acquire exclusive lock), F_RDLCK (acquire shared lock),
             F_UNLCK (release lock)

  start: start of lock region relative to offset

  length: <0: locks bytes -length...offset - 1
          >0: locks bytes offset...length - 1

  offset: SEEK_SET (relative to start of file), SEEK_CUR (relative to current
          position), SEEK_END (relative to end of file)

  timeout: <0: blocking
            0: non-blocking
           >0: timeout in milliseconds

  Returns
  -------

  -1 error
   0 timed out
   1 success

  Caveats
  -------

  If timeout >0, temporarily removes any previously set realtime
  interval timer (ITIMER_REAL).
*/
static int bufio_lock(bufio_stream *s, int lock_type, off_t start, off_t length,
                      short offset, int timeout)
{
  int with_timeout = timeout > 0;

  struct itimerval timer, otimer;
  struct sigaction oact;
  if (with_timeout) {
    // Blocking mode
    timer.it_value.tv_sec = (time_t)(timeout / 1000);
    timer.it_value.tv_usec = (suseconds_t) ((timeout % 1000) * 1000);
    timerclear(&timer.it_interval);
    timerclear(&otimer.it_value);
    timerclear(&otimer.it_interval);

    lock_timeout = 0;
    start_timer(&timer, &otimer, &oact, lock_timeout_handler);
  }

  struct flock f;
  memset(&f, 0, sizeof(f));
  f.l_type = lock_type;
  f.l_start = start;
  f.l_len = length;
  f.l_whence = offset;

  int cmd = timeout == 0 ? F_SETLK : F_SETLKW;
  while (fcntl(s->fd, cmd, &f) == -1) {
    switch (errno) {
      case EAGAIN:
        // Non-blocking call failed
        assert(cmd == F_SETLK && timeout == 0 && !with_timeout);
        debug_print("non-blocking lock failed");
        return 0;

      case EINTR:
        // Received signal
        if (with_timeout && lock_timeout) {
          stop_timer(&otimer, &oact);
          return 0;
        }

        continue;

      default:
        // Any other error is critical
        if (with_timeout)
          stop_timer(&otimer, &oact);

        return -1;
    }
  }

  if (with_timeout)
    stop_timer(&otimer, &oact);

  // Success
  return 1;
}


static inline int bufio_try_read_lock(bufio_stream *stream, size_t size)
{
  assert(!stream->has_read_lock);
  debug_print("(%p, %zu)", (void*)stream, size);

  if (stream->type == BUFIO_LOCKEDFILE) {
    int rc = bufio_lock(stream, F_RDLCK, 0, size, SEEK_CUR, 0);
    if (rc == -1) {
      debug_print("lock failed -- %s", strerror(errno));
      stream->status = -errno;
      return -1;
    } else if (rc == 0) {
      return 0;
    }

    debug_print("acquired");
    stream->has_read_lock = 1;
    stream->read_lock_offset = 0;
  }

  return 1;
}


static inline int bufio_acquire_read_lock(bufio_stream *stream, size_t size, int timeout)
{
  assert(!stream->has_read_lock);

  if (stream->type == BUFIO_LOCKEDFILE) {
    int rc = bufio_lock(stream, F_RDLCK, 0, size, SEEK_CUR, timeout);
    if (rc == -1) {
      debug_print("lock failed -- %s", strerror(errno));
      stream->status = -errno;
      return -1;
    } else if (rc == 0) {
      debug_print("lock timed out");
      stream->status = BUFIO_TIMEDOUT;
      return 0;
    }

    debug_print("acquired\n");
    stream->has_read_lock = 1;
    stream->read_lock_offset = 0;
  }

  return 1;
}


static inline int bufio_release_read_lock(bufio_stream *stream)
{
  if (stream->has_read_lock) {
    int rc = bufio_lock(stream, F_UNLCK, -stream->read_lock_offset, 0, SEEK_CUR, -1);
    assert(rc == 1);  // Releasing a region should never fail

    //fprintf(stderr, "released read lock\n");
    stream->has_read_lock = 0;
  } // else fprintf(stderr, "no release of read lock required\n");

  return 0;
}



static inline int bufio_acquire_write_lock(bufio_stream *stream)
{
  if (stream->type == BUFIO_LOCKEDFILE && !stream->has_write_lock) {
    int rc = bufio_lock(stream, F_WRLCK, 0, 0, SEEK_CUR, stream->io_timeout_ms);
    if (rc == -1) {
      debug_print("failed -- %s\n", strerror(errno));
      stream->status = -errno;
      return -1;
    } else if (rc == 0) {
      debug_print("timed out\n");
      stream->status = BUFIO_TIMEDOUT;
      return 0;
    }

    debug_print("acquired\n");
    stream->has_write_lock = 1;
    stream->write_lock_offset = 0;
  } else debug_print("no need");

  return 1;
}


static inline int bufio_release_write_lock(bufio_stream *stream)
{
  if (stream->has_write_lock) {
    int rc = bufio_lock(stream, F_UNLCK, -stream->write_lock_offset, 0, SEEK_CUR, -1);
    assert(rc == 1);  // Releasing a region should never fail

    debug_print("released");
    stream->has_write_lock = 0;
  }

  return 0;
}


// Logging functionality
static int logstring(const char *i, const char *s1)
{
  if(i) return fprintf(stderr,"%s: %s\n",i,s1);
  else return 0;
}

static int log1string(const char *i, const char *s1, const char *s2)
{
  if(i) return fprintf(stderr,"%s: %s %s\n",i,s1,s2);
  else return 0;
}

static int log2string(const char *i, const char *s1, const char *s2, const char *s3)
{
  if(i) return fprintf(stderr,"%s: %s %s %s\n",i,s1,s2,s3);
  else return 0;
}

static int loginetadr(const char *i, const char *s1, unsigned char *sa, int p)
{
  if(i) return fprintf(stderr,"%s: %s %d.%d.%d.%d:%u\n",
    i,s1,sa[0],sa[1],sa[2],sa[3],ntohs(p));
  else return 0;
}


#ifdef SO_NOSIGPIPE
static void ignore_sigpipe(int socket)
#else
static void ignore_sigpipe(int socket __attribute__((__unused__)))
#endif
{
  // TODO: See
  //  <http://www.microhowto.info/howto/ignore_sigpipe_without_affecting_other_threads_in_a_process.html>
  // for the proper way to deal with this when SO_NOSIGPIP is not available or does not succeed

  #ifdef SO_NOSIGPIPE
  // Ignore SIGPIPE for this socket only
  int so_nosigpipe = 1;
  if (setsockopt(socket, SOL_SOCKET, SO_NOSIGPIPE, &so_nosigpipe, sizeof(so_nosigpipe)) < 0) {
    // Ignore SIGPIPE globally
    signal(SIGPIPE, SIG_IGN);
  }
  #else
  // Ignore SIGPIPE globally
  signal(SIGPIPE, SIG_IGN);
  #endif
}


// Poll which automatically restarts on EINTR and EAGAIN
static inline int safe_poll(struct pollfd fds[], nfds_t nfds, int timeout, bufio_stream_type stream_type)
{
  // TODO: Automatically decrement timeout, use ppoll on Linux
  int rc;
  int i = 0;
  int num_loops = 0;
#ifdef __MACH__
  if (stream_type == BUFIO_FIFO && timeout != 0) {
    // Work around macOS returning 0 for named pipes even though data arrives
    // within the timeout. This bug exists at least up to macOS Sonoma 14.7. We
    // could simply call poll with timeout = 0 after hitting the timeout. To
    // reduce the stuttering we split the timeout into periods of at most 20 ms
    // and repeat poll as many times as requested (indefinitely for timeout = -1).
    const int max_poll_period_msec = 20;
    if (timeout == -1) {
      // Poll indefinitely in short steps
      num_loops = -1;
      timeout = max_poll_period_msec;
    } else if (timeout > 0 && timeout < 2 * max_poll_period_msec) {
      // Split interval into 2 polls
      num_loops = 1;
      if (timeout > 1)
        timeout /= 2;
    } else if (timeout >= 2 * max_poll_period_msec) {
      // Loop as many times as needed in short steps: the initial poll
      // plus num_loops retries cover the requested timeout (exact for
      // multiples of the slice, overshooting by less than one slice
      // otherwise)
      num_loops = (timeout + max_poll_period_msec - 1) / max_poll_period_msec - 1;
      timeout = max_poll_period_msec;
    }
  }
#else
  (void) stream_type;
#endif

  do {
    rc = poll(fds, nfds, timeout);
    if (BUFIO_DEBUG && nfds > 0)
      debug_print("rc=%d, i=%d, nl=%d, timeout=%d, events=%d, revents=%d, error=%s", rc, i, num_loops, timeout, fds[0].events, fds[0].revents, rc == -1 ? strerror(errno): "none");
  } while (((rc == -1) && (errno == EINTR || errno == EAGAIN)) ||
           (rc == 0 && (num_loops < 0 || i++ < num_loops)));  // num_loops < 0 polls indefinitely

  return rc;
}


// Sets the status of stream after safe_poll() did not report the requested
// event. Has to be called before errno is modified. Checks rc first because
// revents is stale if poll failed.
static inline void set_poll_status(bufio_stream *stream, int rc, short revents)
{
  if (rc == -1)
    stream->status = -errno;
  else if (rc == 0)
    stream->status = BUFIO_TIMEDOUT;
  else if (revents & POLLHUP)
    stream->status = BUFIO_EPIPE;
  else  // POLLERR or POLLNVAL
    stream->status = -EIO;  // EIO comes closest to "an exceptional condition"
}


// A 0-byte read on a regular file or (character or block) device (e.g.
// stdin redirected from a file or /dev/null) always means EOF. This is checked
// with fstat rather than poll: on macOS, poll() on /dev/null doesn't report
// POLLIN, while regular files do report POLLIN on macOS and Linux. Pipes stat
// as FIFOs and sockets as sockets, so fstat separates file/device backing
// from pipes deterministically on all platforms.
static inline int fd_is_file_or_dev(int fd)
{
  struct stat st;
  return fstat(fd, &st) == 0 &&
         (S_ISREG(st.st_mode) || S_ISCHR(st.st_mode) || S_ISBLK(st.st_mode));
}


// Millisecond sleep replacing the deprecated usleep(). Unlike usleep,
// nanosleep does not touch errno on success (usleep does even so on macOS).
static inline void sleep_msec(long msec)
{
  struct timespec ts = { msec / 1000, (msec % 1000) * 1000000L };
  nanosleep(&ts, NULL);
}


// Force non-blocking I/O, preserving existing status flags. If the flags
// cannot be read, leave them untouched rather than overwriting them.
static inline void set_nonblocking(int fd)
{
  int flags = fcntl(fd, F_GETFL);
  if (flags != -1)
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}


static inline struct timespec timespec_add_ms(struct timespec ts, long ms)
{
  ts.tv_sec += ms / 1000;
  ts.tv_nsec += (ms % 1000) * 1000000L;
  if (ts.tv_nsec >= 1000000000L) {
    ts.tv_sec += 1;
    ts.tv_nsec -= 1000000000L;
  }
  return ts;
}


// Milliseconds from now until *deadline (negative if expired).
static inline long ms_until_deadline(const struct timespec *deadline)
{
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return (deadline->tv_sec - now.tv_sec) * 1000
       + (deadline->tv_nsec - now.tv_nsec) / 1000000;
}


static inline void *bufio_memcpy(void *dst, const void *src, size_t n)
{
  if (n == sizeof(int)) {
    // Quickly handle frequent case of int-sized request (e.g. tags). Note
    // that "(int *) dst = (src *) src" has not been used because this could
    // create unaligned accesses on strictly aligned platforms (i.e., we let
    // the compiler decide how to optimise this for the target platform).
    char *cdst = (char *) dst;
    char *csrc = (char *) src;
    *cdst++ = *csrc++;
    *cdst++ = *csrc++;
    *cdst++ = *csrc++;
    *cdst = *csrc;
    return dst;
  }

  return memcpy(dst, src, n);
}


// Removes the first size bytes from the output buffer. Required on every exit
// after writing a part of the buffer to avoid writing this part again on the
// next flush.
static inline void bufio_consume_output(bufio_stream *stream, size_t size)
{
  stream->output_buffer_tail -= size;
  memmove(stream->output_buffer_base, stream->output_buffer_base + size,
          stream->output_buffer_tail);
}


/*
  Sets the buffer size to size bytes. If size is zero, a default size will be
  used. For bidirectional streams, symmetric buffers are set up. Any buffered
  input or output data which do not fit into the new buffers are discarded.

  Returns 0 on success. If an error occurs, existing buffers are freed and -1
  is returned.
*/
static int bufio_set_buffer(bufio_stream *stream, size_t size)
{
  if (size == 0)
    size = BUFIO_BUFSIZE;

  if (stream->input_buffer_fill > size)
    fprintf(stderr, "bufio_set_buffer: Truncating input buffer\n");

  if (stream->output_buffer_tail > size)
    fprintf(stderr, "bufio_set_buffer: Truncating output buffer\n");

  void *buf;
  if ((buf = realloc(stream->input_buffer_base, size)) == NULL)
    goto free_and_out;

  stream->input_buffer_base = (char *) buf;
  stream->input_buffer_size = stream->input_buffer_base ? size : 0;
  stream->input_buffer_head = 0;
  stream->input_buffer_tail = 0;
  stream->input_buffer_fill = 0;

  if ((buf = realloc(stream->output_buffer_base, size)) == NULL)
    goto free_and_out;

  stream->output_buffer_base = (char *) buf;
  stream->output_buffer_size = stream->output_buffer_base ? size : 0;
  stream->output_buffer_tail = 0;

  return 0;

free_and_out:
  if (stream->input_buffer_base) {
    free(stream->input_buffer_base);
    stream->input_buffer_base = NULL;
  }

  if (stream->output_buffer_base) {
    free(stream->output_buffer_base);
    stream->output_buffer_base = NULL;
  }

  return -1;
}


static int accept_socket(bufio_stream *stream, int timeout, const char* info)
{
    struct pollfd poll_in;
    poll_in.fd = stream->fd;
    poll_in.events = POLLIN;

    int rc = safe_poll(&poll_in, 1, timeout, stream->type);
    if (rc == 0) {
      stream->status = BUFIO_TIMEDOUT;
      logstring(info, "listen timeout");
      return 0;
    }

    if (rc < 0) {
      stream->status = -errno;
      log1string(info, "listen error ... ", strerror(errno));
      return -1;
    }

    struct sockaddr_in client_address;
    socklen_t address_size = sizeof(client_address);
    int cs = accept(stream->fd, (struct sockaddr *) &client_address, &address_size);
    unsigned char *sa = (unsigned char *) &client_address.sin_addr.s_addr;
    if (cs < 0) {
      stream->status = -errno;
      log1string(info, "accept failed ...", strerror(errno));
      return -1;
    }

    close(stream->fd);
    stream->fd = cs;
    ignore_sigpipe(stream->fd);
    set_nonblocking(stream->fd);

    loginetadr(info, "connection established", sa, client_address.sin_port);

    return 1;
}


/*=== Function ===============================================================*/

bufio_stream *bufio_open(const char *peername,
                         const char *opt,
                         int timeout,
                         int bufsize,
                         const char *info)

/*--- Description ------------------------------------------------------------//

Open a connection or file.

peername can be a plain file name, "-" for stdin/stdout, or

tcp://listen/<port>             to listen to port at all interfaces;
tcp://listen/<port>/<nodename>  to listen to port at nodename interface;
tcp://connect/<port>/<nodename> to listen to port and nodename;
udp://connect/<port>/<nodename> to connect to port at nodename;
file://<filename>               to open a file;
lockedfile://<filename>         to open a file with region locking (see below);
mem://<address:%p>/<size:%zu>   to access a memory address up to size_t length,
                                  skips buffering.

Other protocols might be implemeted later, e.g.,
tty://dev/ttyUS0/raw/speed:9600 or pipe://read/pipefile

opt specifies the mode of file I/O, if a file has been opened. See fopen(3)
for modes supported. This parameter is currently ignored for tcp streams,
which are always bidirectional. Also, standard streams (stdin, stdout) are
unidirectional. Opening "-" duplicates the underlying standard stream and
operates on the duplicate, so bufio_close leaves the standard streams
themselves open (downstream readers see EOF only once the process closes
them or exits). Non-blocking I/O is enabled for the lifetime of the stream
(the original flags are restored on bufio_close). Standard input redirected
from a named pipe (FIFO) reports EPIPE rather than EOF when no writer is
attached. If required, files are created with rw-rw-r--.

timeout specifies the time to wait for a connection in milliseconds. Specify
-1 to block indefinitely. If the target is a named pipe (created with mkfifo)
and mode is "w", bufio_open waits this amount of time for a reader to attach
to the pipe (checked in 50 ms steps with an exact final partial step;
smaller positive timeouts are extended to 50 ms). A timeout of 0 checks once
for an attached reader, so the result is only a snapshot: use a positive
timeout when the reader may still be starting. Opening a named pipe in mode
"r" doesn't wait: it succeeds immediately, and reads report BUFIO_EOF until a
writer attaches.

Poll and I/O operations on a newly opened stream block indefinitely by
default; use bufio_timeout() to change this.

bufsize specifies the buffer size in Byte. If 0 a default value will be used.

info is used as a prefix for log messages to stderr. If Null, no logging is
performed.

The function returns a valid pointer to a bufio_stream or Null if no
connection or file could be opened within the specified timeout.

//--- Note -------------------------------------------------------------------//

If timeout is smaller than a reasonable value for the type of connection it is
extended (currently 0 to 100 ms for TCP connect/listen, because a connect
cannot complete in zero time, and 1 to 50 ms for FIFO writer attach). -1
blocks indefinitely.

For TCP, resolution time is counted against timeout, but resolution itself
cannot be interrupted, so bufio_open returns within about max(timeout,
resolution time + 100 ms) plus scheduling jitter. Pass a numeric address to
avoid resolution entirely -- it is recognised without consulting the resolver.

Locked files are handled in the following way: bufio_write acquires an exclusive
region lock from the current position until infinity. To minimise overhead, the
lock is not released immediately, so that subsequent write operations can reuse
the lock. bufio_flush (and bufio_close) acquires the lock if it is not held yet
and releases it afterwards. This may block if another process holds a lock, see
bufio_timeout. bufio_read and bufio_wait try to obtain a shared lock of the
appropriate length (requested bytes or a single byte) for each read that is
issued.

The mem://<pointer>/<size> target enables I/O without buffering and does not
write to a stream. It reads to or writes from an externally allocated block of
memory (bufio_open with 'r' or 'w' mode, respectively). With each bufio_read or
bufio_write, the internally kept offset into the memory block will be advanced.
The pointer can be re-set using bufio_set_mem_field. The writing side can also
make use of bufio_flush to reset the write offset to 0. The memory field set
with bufio_set_mem_field remains externally managed and will not be freed.

//--- Side effects -----------------------------------------------------------//

On systems which do not support ignoring SIGPIPE for specific file descriptors
(e.g., Linux), the function sets the pipe signal to be ignored globally with

  signal(SIGPIPE, SIG_IGN);

This also applies when opening pipes and named pipes (FIFOs), not just
sockets. This may affect the rest of your code, but there is no other way
to avoid the horror of signalling in Unix kernels. SIGPIPE signals can be
enabled manually afterwards, but this is at your risk and care has to be
taken that the application code does not crash during writes to a broken
pipe.

//----------------------------------------------------------------------------*/
{
  int port = 0;
  int type = 0;
  char name[1025] = {0};
  unsigned char *sa;
  int socket_type = 0;

  void* mem_addr = NULL;
  size_t mem_size = 0;

  // Guess stream type from peername
  if (sscanf(peername, "tcp://connect/%d/%1024s", &port, name) > 0) {
    socket_type = SOCK_STREAM;
    type = 'c';
  } else if (sscanf(peername, "tcp://listen/%d/%1024s", &port, name) > 0) {
    socket_type = SOCK_STREAM;
    type = 'l';
  } else if (sscanf(peername, "tcp://serve/%d/%1024s", &port, name) > 0) {
    socket_type = SOCK_STREAM;
    type = 'L';
  } else if (sscanf(peername, "udp://connect/%d/%1024s", &port, name) > 0) {
    socket_type = SOCK_DGRAM;
    type = 'c';
  } else if (sscanf(peername, "mem://%p/%zu", (void**)&mem_addr, &mem_size) == 2) {
    type = 'm';
  } else if (strncmp(peername, "file://", 7) == 0) {
    peername += 7;
    type = 'f';
  } else {
    // Interpret as filename
    type = 'f';
  }

  // Create and populate structure
  bufio_stream *stream = (bufio_stream *) calloc(1, sizeof(bufio_stream));
  if (stream == NULL) {
    logstring(info, "failed to allocate stream: out of memory");
    return NULL;
  }

  // I/O and poll operations block indefinitely unless bufio_timeout()
  // is used to change this (applies to all stream types).
  stream->io_timeout_ms = -1;

  // No saved fcntl flags unless a "-" stream is opened below.
  stream->saved_fl = -1;

  // Set stream mode and type
  stream->mode = O_NONBLOCK;
  if (type == 'f') {
    stream->type = BUFIO_FILE;

    if (strcmp(opt, "r") == 0) {
      stream->mode |= O_RDONLY;
    } else if (strcmp(opt, "r+") == 0) {
      stream->mode |= O_RDWR;
    } else if (strcmp(opt, "w") == 0) {
      stream->mode |= O_WRONLY | O_CREAT | O_TRUNC;
    } else if (strcmp(opt, "w+") == 0) {
      stream->mode |= O_RDWR | O_CREAT;
    } else {
      log2string(info, "invalid mode", opt, "for file.");
      goto free_and_out;
    }
  } else if (type == 'm') {
    stream->type = BUFIO_MEM;

    if (strcmp(opt, "r") == 0) {
      stream->mode |= O_RDONLY;
    } else if (strcmp(opt, "w") == 0) {
      stream->mode |= O_WRONLY;
    } else {
      log2string(info, "invalid mode", opt, "for mem.");
      goto free_and_out;
    }
  } else {
    if (type == 'L')
      stream->type = BUFIO_LISTEN_SOCKET;
    else
      stream->type = BUFIO_SOCKET;
    stream->mode |= O_RDWR;
  }

  // Handle file open
  if (stream->type == BUFIO_FILE) {
    if (strcmp(peername, "-") == 0) {
      // Handle standard streams (unidirectional). The fd is duplicated so
      // that bufio_close() leaves the standard streams themselves open.
      stream->type = BUFIO_PIPE;  // TODO: Restructure code
      if (stream->mode & O_WRONLY) {
        stream->fd = dup(STDOUT_FILENO);  // Write-only
        if (stream->fd == -1) {
          logstring(info, "failed to duplicate stdout");
          goto free_and_out;
        }
      } else if ((stream->mode & O_RDWR) == 0) {
        stream->fd = dup(STDIN_FILENO);  // Read-only
        if (stream->fd == -1) {
          logstring(info, "failed to duplicate stdin");
          goto free_and_out;
        }
      } else {
        // Read/write
        log2string(info, "invalid mode", opt, "for standard stream");
        goto free_and_out;
      }
      // Force non-blocking I/O, saving the original flags for bufio_close.
      // Flags live on the open-file description shared with the original fd.
      int std_flags = fcntl(stream->fd, F_GETFL);
      if (std_flags != -1) {
        stream->saved_fl = std_flags;
        fcntl(stream->fd, F_SETFL, std_flags | O_NONBLOCK);
      }
    } else {
      if (sscanf(peername, "lockedfile://%1024s", name) > 0)
        stream->type = BUFIO_LOCKEDFILE;
      else
        strncpy(name, peername, 1024);

      int stat_rc;
      struct stat statbuf;
      if ((stat_rc = stat(name, &statbuf)) == -1 && (errno != ENOENT || !(stream->mode & O_CREAT))) {
        log1string(info, "stat failed --", strerror(errno));
        goto free_and_out;
      }

      // Check type of file
      if (!stat_rc && S_ISDIR(statbuf.st_mode)) {
        log1string(info, "can not open directory", name);
        goto free_and_out;
      } else if (!stat_rc && S_ISFIFO(statbuf.st_mode)) {
        // TODO: LOCKEDFIFO?
        stream->type = BUFIO_FIFO;
        if (timeout < 0)
          timeout = -1;
        else if (timeout > 0 && timeout < 50)
          timeout = 50;
      }

      // Open file
      mode_t file_flags = S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP | S_IROTH;
      while ((stream->fd = open(name, stream->mode, file_flags)) == -1) {
        if (stream->type != BUFIO_FIFO || !(stream->mode & O_WRONLY))
          break;

        assert(stream->type == BUFIO_FIFO);
        if (errno != ENXIO)
          break;  // genuine error, not "no reader attached"

        // For a writer on namedpipe, wait for a reading process until the timeout is reached
        if (timeout == 0)
          break;  // fail fast
        if (timeout > 50) {
          sleep_msec(50);
          timeout -= 50;
        } else if (timeout == -1) {
          sleep_msec(50);  // wait indefinitely
        } else {
          sleep_msec(timeout);  // final partial slice, then retry once below
          timeout = 0;
        }
      }

      if (stream->fd == -1) {
        log2string(info, "failed to open file with mode", opt, name);
        goto free_and_out;
      }

      // TOCTOU guard: the path may have been replaced between stat() and
      // open() (only write-mode opens can create). A FIFO-typed stream on
      // a non-FIFO fd would misapply FIFO EOF/EPIPE semantics, so fail.
      if (stream->type == BUFIO_FIFO) {
        struct stat fd_stat;
        if (fstat(stream->fd, &fd_stat) != 0 || !S_ISFIFO(fd_stat.st_mode)) {
          log2string(info, "file replaced between stat and open", opt, name);
          goto close_free_and_out;
        }
      }
    }

    if (bufio_set_buffer(stream, bufsize > 0 ? bufsize : BUFIO_BUFSIZE) != 0) {
      logstring(info, "can not create buffer");
      goto close_free_and_out;
    }

    if (stream->type == BUFIO_FIFO || stream->type == BUFIO_PIPE)
      ignore_sigpipe(stream->fd);

    return stream;
  }

  if (stream->type == BUFIO_MEM) {
    stream->mem_addr = (char*)mem_addr;
    stream->mem_size = mem_size;
    stream->mem_offset = 0;

    return stream;
  }

  // Handle socket connection
  // Fill address information. Note that 'address' deliberately carries no
  // initialiser: the gotos above jump into its scope, which C++ permits only for
  // vacuous initialisation.
  struct sockaddr_in address;
  memset(&address, 0, sizeof(address));
  address.sin_addr.s_addr = INADDR_ANY;
  address.sin_family = AF_INET;
  address.sin_port = htons(port);

  // A single monotonic deadline covers resolution, connect(), poll() and the
  // sleeps between refused-connection retries, so none of them can overrun the
  // timeout. Timeouts in 0...100 ms are extended once to the minimum connect
  // window (100 ms); -1 waits indefinitely.
  // Note that 'has_deadline'/'connect_deadline' deliberately carry no
  // initialiser: the gotos above jump into their scope, which C++ permits only
  // for vacuous initialisation (see 'address' above).
  int has_deadline;
  struct timespec connect_deadline;
  if (timeout >= 0 && timeout < 100)
    timeout = 100;
  has_deadline = (timeout >= 0);
  if (has_deadline) {
    clock_gettime(CLOCK_MONOTONIC, &connect_deadline);
    connect_deadline = timespec_add_ms(connect_deadline, timeout);
  }

  if (name[0]) {
    // Use getaddrinfo (rather than gethostbyname) to resolve the name. A numeric
    // address is recognised without consulting the resolver.
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;  // bufio is IPv4-only; see sockaddr_in above
    hints.ai_socktype = socket_type;

    // getaddrinfo has no timeout parameter and the resolver's own limits are not
    // portably settable, so resolution is counted against the deadline above
    // but cannot itself be interrupted.
    struct addrinfo *resolved = NULL;
    int gai_rc = getaddrinfo(name, NULL, &hints, &resolved);

    if (has_deadline) {
      // Guarantee a minimum connect window after resolution: without this, a
      // resolution consuming the whole timeout would fail at once (remaining
      // 0) while one leaving 1 ms would still get 100 ms via the extension
      // above.
      if (ms_until_deadline(&connect_deadline) < 100) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        connect_deadline = timespec_add_ms(now, 100);
      }
    }

    if (gai_rc != 0) {
      log2string(info, "can not resolve host", name, gai_strerror(gai_rc));
      goto free_and_out;
    }

    // AF_INET was requested, so the result has to be a sockaddr_in
    assert(resolved->ai_addrlen == sizeof(address));
    address.sin_addr.s_addr = ((struct sockaddr_in *) resolved->ai_addr)->sin_addr.s_addr;
    freeaddrinfo(resolved);
  }

  sa = (unsigned char *) &address.sin_addr.s_addr;
  stream->fd = socket(AF_INET, socket_type, 0);
  if (stream->fd == -1) {
    logstring(info, "create socket failed");
    goto free_and_out;
  }

  ignore_sigpipe(stream->fd);

  if (type == 'l' || type == 'L') {
    // Handle server connection
    int so_resueaddr = 1;
    if ((setsockopt(stream->fd, SOL_SOCKET, SO_REUSEADDR, &so_resueaddr, sizeof(so_resueaddr)) < 0))
      logstring(info, "can not set socketopt/reuseaddr");

    if (bind(stream->fd, (struct sockaddr *) &address, (socklen_t) sizeof(address)) == -1) {
      log1string(info,"bind failed ...", strerror(errno));
      goto close_free_and_out;
    }

    if (listen(stream->fd, 1) < 0) {
      log1string(info, "listen failed ...", strerror(errno));
      goto close_free_and_out;
    }

    loginetadr(info, "server waiting for connections", sa, address.sin_port);
    if (stream->type != BUFIO_LISTEN_SOCKET) {
      int accept_timeout;
      if (!has_deadline)
        accept_timeout = -1;
      else {
        long remaining_ms = ms_until_deadline(&connect_deadline);
        accept_timeout = remaining_ms < 0 ? 0 : (int) remaining_ms;
      }
      if (accept_socket(stream, accept_timeout, info) != 1)
        goto close_free_and_out;
    }
  } else {
    // Handle client connection
    loginetadr(info, "connecting to", sa, address.sin_port);

    // Connect non-blocking so that the timeout can be enforced with poll: a
    // blocking connect() to a host which drops SYNs would stay in SYN_SENT
    // until the kernel exhausts its SYN retries.
    set_nonblocking(stream->fd);

    while (1) {
      int rc = connect(stream->fd, (struct sockaddr *) &address, (socklen_t) sizeof(address));
      debug_print("connect rc %d errno %d desc %s", rc, errno, strerror(errno));
      if (rc == 0) {
        break;
      }

      int connect_errno = errno;
      int so_error = connect_errno;

      if (connect_errno != EINPROGRESS) {
        // Immediate error (e.g. ECONNREFUSED on loopback). Only a refused
        // connection is retryable (the server may still appear within the
        // timeout); anything else fails immediately.
        if (connect_errno != ECONNREFUSED) {
          log1string(info, "connect failed /", strerror(connect_errno));
          goto close_free_and_out;
        }
        // Fall through to the retry logic below.
      } else {
        long remaining_ms = has_deadline ? ms_until_deadline(&connect_deadline) : -1;
        int poll_timeout = !has_deadline ? -1 : (remaining_ms < 0 ? 0 : (int) remaining_ms);

        struct pollfd poll_out;
        poll_out.fd = stream->fd;
        poll_out.events = POLLOUT;
        poll_out.revents = 0;

        int poll_rc = safe_poll(&poll_out, 1, poll_timeout, stream->type);
        if (poll_rc == 0) {
          logstring(info, "connect timeout");
          goto close_free_and_out;
        }

        if (poll_rc < 0) {
          log1string(info, "connect poll failed /", strerror(errno));
          goto close_free_and_out;
        }

        // A pending connect reports its result only via SO_ERROR. revents is not
        // examined because a failed connect signals POLLOUT together with POLLERR
        // on Berkeley-derived kernels but POLLERR alone on SVR4-derived ones;
        // POLLERR is reported regardless of the requested events in either case.
        so_error = 0;
        socklen_t so_error_size = sizeof(so_error);
        if (getsockopt(stream->fd, SOL_SOCKET, SO_ERROR, &so_error, &so_error_size) != 0) {
          log1string(info, "can not get socketopt/error /", strerror(errno));
          goto close_free_and_out;
        }

        if (so_error == 0) {
          break;
        }

        if (so_error != ECONNREFUSED) {
          log1string(info, "connect failed /", strerror(so_error));
          goto close_free_and_out;
        }
        // Refused: fall through to the retry logic below.
      }

      // Connection refused: retry until the deadline expires so that a delayed
      // server (see tests/bufio_test_delayed_tcp_connect.c) can still be
      // reached. Linux would accept retrying connect() directly, Apple/BSD
      // require closing and reopening the socket.
      assert(so_error == ECONNREFUSED || connect_errno == ECONNREFUSED);
      long remaining_ms = has_deadline ? ms_until_deadline(&connect_deadline) : -1;
      if (has_deadline && remaining_ms <= 0) {
        log1string(info, "connect timeout /", strerror(so_error != 0 ? so_error : connect_errno));
        goto close_free_and_out;
      }

      close(stream->fd);
      if ((stream->fd = socket(AF_INET, socket_type, 0)) == -1) {
        logstring(info, "create socket failed");
        goto free_and_out;
      }
      ignore_sigpipe(stream->fd);
      set_nonblocking(stream->fd);

      if (!has_deadline) {
        sleep_msec(50);  // wait indefinitely
      } else {
        // Sleep at most until the deadline; the next loop iteration then
        // performs one final immediate attempt.
        sleep_msec(remaining_ms < 50 ? remaining_ms : 50);
      }
    }
  }

  set_nonblocking(stream->fd);

  if (bufio_set_buffer(stream, bufsize > 0 ? bufsize : BUFIO_BUFSIZE) != 0) {
    logstring(info, "can not create buffer");
    goto close_free_and_out;
  }

  if (stream->type != BUFIO_LISTEN_SOCKET)
    loginetadr(info, "connection established, peer", sa, address.sin_port);
  return stream;

close_free_and_out:
  close(stream->fd);

free_and_out:
  free(stream);
  return NULL;
}


/*=== Function ===============================================================*/

size_t bufio_read(bufio_stream *stream,
                  void *ptr,
                  size_t size)

/*--- Description ------------------------------------------------------------//

Attempts to read size bytes of data from stream into the buffer pointed to by
ptr. If buffered data is present, this is copied first. Otherwise, bufio tries
to fill its read buffer as much as possible with one read operation.

//--- Return values ----------------------------------------------------------//

Upon successful completion, the number of bytes actually read and placed in
the buffer is returned. If this is less than requested, an error has occured
and the status code of the stream was set.

//--- Status codes -----------------------------------------------------------//

  BUFIO_TIMEDOUT A read operation or poll timed out.

  BUFIO_EOF      Reached end-of-file: regular files, or a named pipe (FIFO)
                 with no writer attached. The latter is retryable (use
                 bufio_wait to wait for new data or for a writer to attach).
                 Stdin backed by a file or device (e.g. "./prog < input.txt",
                 /dev/null) also reports EOF.

  BUFIO_EPIPE    The writer of an anonymous pipe hung up, the peer shut
                 down the socket connection, or an exceptional condition
                 such as a low-level I/O error has occurred on the device
                 or socket.

//----------------------------------------------------------------------------*/

{
  if (size == 0 || stream->type == BUFIO_LISTEN_SOCKET) {
    debug_print("size 0");
    return 0;
  }

  if (stream->type == BUFIO_MEM) {
    if (!stream->mem_addr || (stream->mode & O_ACCMODE) != O_RDONLY) {
      stream->status = BUFIO_EPIPE;
      return 0;
    }

    size_t readable_bytes = stream->mem_size - stream->mem_offset;
    size_t bytes_to_read = size < readable_bytes ? size : readable_bytes;
    if (bytes_to_read < size) {
      debug_print("reading %zu bytes, but %zu were requested", bytes_to_read, size);
      stream->status = BUFIO_EOF;
    }

    bufio_memcpy(ptr, stream->mem_addr + stream->mem_offset, bytes_to_read);
    stream->mem_offset += bytes_to_read;
    return bytes_to_read;
  }

  if (size <= stream->input_buffer_fill) {
    // Destination can be filled completely from buffer
    debug_print("copying %zu bytes", size);
    bufio_memcpy(ptr, stream->input_buffer_base + stream->input_buffer_head, size);

    size_t remaining_bytes = stream->input_buffer_fill - size;
    if (remaining_bytes > 0) {
      // Adjust head
      // TODO: This eats away and blocks bits of the buffer; test bipartite or
      // circular buffer for speed gains
      stream->input_buffer_head += size;
      stream->input_buffer_fill -= size;
    } else {
      // Reset buffer
      stream->input_buffer_head = 0;
      stream->input_buffer_tail = 0;
      stream->input_buffer_fill = 0;
    }

    return size;
  }

  // Not enough data in buffer: copy buffered data and perform read
  debug_print("reading %zu bytes, %zu from buffer", size, stream->input_buffer_fill);
  size_t remaining_bytes = size - stream->input_buffer_fill;

  if (stream->input_buffer_fill > 0) {
    // Fill first part of destination from buffer
    bufio_memcpy(ptr, stream->input_buffer_base + stream->input_buffer_head,
                 stream->input_buffer_fill);
    stream->input_buffer_head = 0;
    stream->input_buffer_tail = 0;
    stream->input_buffer_fill = 0;
  }

  assert(stream->input_buffer_head == 0 && stream->input_buffer_tail == 0 &&
         stream->input_buffer_fill == 0);

  struct iovec read_vec[2];
  read_vec[1].iov_base = stream->input_buffer_base;
  read_vec[1].iov_len = stream->input_buffer_size;

  struct pollfd poll_in;
  poll_in.fd = stream->fd;
  poll_in.events = POLLIN;
  poll_in.revents = 0;

  if (bufio_try_read_lock(stream, remaining_bytes + stream->input_buffer_size) != 1) {
    if (bufio_acquire_read_lock(stream, remaining_bytes, stream->io_timeout_ms) != 1)
      return size - remaining_bytes;

    read_vec[1].iov_len = 0;
  }

  int poll_rc = 0;
  do {
    read_vec[0].iov_base = (char *) ptr + (size - remaining_bytes);
    read_vec[0].iov_len = remaining_bytes;

    errno = 0;
    ssize_t nbytes = readv(stream->fd, read_vec, 2);
    if (nbytes == -1) {
      if (errno == EAGAIN || errno == EINTR)
        continue;

      // General I/O error, see readv(2)
      debug_print("error");
      stream->status = -errno;
      bufio_release_read_lock(stream);
      return size - remaining_bytes;
    }

    // A 0-byte read on a file/device-backed fd means EOF
    if (nbytes == 0 && fd_is_file_or_dev(stream->fd)) {
      debug_print("eof with %zu remaining bytes (%zu bytes requested)", remaining_bytes, size);
      stream->status = BUFIO_EOF;
      bufio_release_read_lock(stream);
      return size - remaining_bytes;
    }

    // Read returns 0 to indicate EOF when POLLIN is pending or when no
    // writer is attached to a named pipe ("fifo") - or an anonymous pipe
    // (on macOS only!); regular files and devices return above; see pipe(7)
    if (nbytes == 0 &&
        ((poll_in.revents & POLLIN) || stream->type == BUFIO_FIFO)) {
#ifdef __MACH__
      if (stream->type == BUFIO_PIPE) {
        debug_print("pipe error with %zu remaining bytes (%zu bytes requested)", remaining_bytes, size);
        stream->status = BUFIO_EPIPE;
        bufio_release_read_lock(stream);
        return size - remaining_bytes;
      }
#endif
      // An orderly peer shutdown on a socket is terminal: no data will
      // ever arrive again, so report EPIPE rather than EOF.
      if (stream->type == BUFIO_SOCKET) {
        debug_print("socket shutdown with %zu remaining bytes (%zu bytes requested)", remaining_bytes, size);
        stream->status = BUFIO_EPIPE;
        bufio_release_read_lock(stream);
        return size - remaining_bytes;
      }
      // Reached end-of-file
      debug_print("eof with %zu remaining bytes (%zu bytes requested)", remaining_bytes, size);
      stream->status = BUFIO_EOF;
      bufio_release_read_lock(stream);
      return size - remaining_bytes;
    }

    assert(nbytes >= 0);
    stream->read_lock_offset += nbytes;

    if ((size_t) nbytes > remaining_bytes) {
      stream->input_buffer_tail = nbytes - remaining_bytes;
      stream->input_buffer_fill = stream->input_buffer_tail;
      remaining_bytes = 0;
      debug_print("read %zu bytes, placed %zu bytes in buffer", nbytes, stream->input_buffer_fill);
    } else {
      debug_print("read %zu bytes", (size_t) nbytes);
      remaining_bytes -= nbytes;
    }
  } while (remaining_bytes > 0 &&
           (poll_rc = safe_poll(&poll_in, 1, stream->io_timeout_ms, stream->type)) == 1 &&
           poll_in.revents & POLLIN);

  if (remaining_bytes > 0) {
    set_poll_status(stream, poll_rc, poll_in.revents);
    debug_print("poll returned %d with %zu remaining bytes (%zu bytes requested, timeout=%d)", poll_rc, remaining_bytes, size, stream->io_timeout_ms);
  }

  bufio_release_read_lock(stream);

  return size - remaining_bytes;
}


/*=== Function ===============================================================*/

size_t bufio_write(bufio_stream *stream,
                   const void *ptr,
                   size_t size)

/*--- Description ------------------------------------------------------------//

Attempts to write all buffered data and the size bytes of data from the buffer
pointed to by ptr to stream. If enough space is left in the local write
buffer, the data is buffered instead.

//--- Return values ----------------------------------------------------------//

Upon successful completion, the number of bytes from the given buffer that
have been buffered or written is returned. If this is less than requested, an
error has occured and the status code of the stream was set.

//--- Status codes -----------------------------------------------------------//

  BUFIO_TIMEDOUT A write operation or poll timed out.

  BUFIO_NOSPACE  Not enough space available to complete write operation.

  BUFIO_EPIPE    The device or socket has been disconnected or an exceptional
                 condition such as a low-level I/O error has occurred on the
                 device or socket.

//----------------------------------------------------------------------------*/

{
  struct pollfd poll_out;
  poll_out.fd = stream->fd;
  poll_out.events = POLLOUT;
  poll_out.revents = 0;

  if (size == 0 || stream->type == BUFIO_LISTEN_SOCKET) {
    debug_print("size 0");
    return 0;
  }

  if (stream->type == BUFIO_MEM) {
    if (!stream->mem_addr || (stream->mode & O_ACCMODE) != O_WRONLY) {
      stream->status = BUFIO_EPIPE;
      return 0;
    }

    size_t writable_bytes = stream->mem_size - stream->mem_offset;
    size_t bytes_to_write = size < writable_bytes ? size : writable_bytes;
    if (bytes_to_write < size) {
      debug_print("writing %zu bytes, but %zu were requested", bytes_to_write, size);
      stream->status = BUFIO_NOSPACE;
    }

    bufio_memcpy(stream->mem_addr + stream->mem_offset, ptr, bytes_to_write);
    stream->mem_offset += bytes_to_write;
    return bytes_to_write;
  }

  if (stream->output_buffer_size - stream->output_buffer_tail >= size) {
    // Copy data into output buffer and advance index
    debug_print("buffering %zu bytes", size);
    bufio_memcpy(stream->output_buffer_base + stream->output_buffer_tail, ptr, size);
    stream->output_buffer_tail += size;

    return size;
  }

  // Remaining buffer too small for data: perform actual writes
  if (bufio_acquire_write_lock(stream) != 1)
    return 0;

  if (stream->output_buffer_tail == 0) {
    // Buffer is empty: write data directly
    debug_print("direct write");
    int poll_rc = 0;
    size_t remaining_bytes = size;
    do {
      ssize_t nbytes = write(stream->fd, ptr, remaining_bytes);
      if (nbytes == -1) {
        if (errno == EAGAIN || errno == EINTR)
          continue;

        debug_print("error in direct write -- %s", strerror(errno));

        // Normalize EPIPE to the enum so bufio_status_str() stays locale-independent.
        stream->status = (errno == EPIPE) ? BUFIO_EPIPE : -errno;
        return size - remaining_bytes;
      }

      // Advance pointer
      assert(nbytes >= 0 && (size_t) nbytes <= remaining_bytes);
      remaining_bytes -= nbytes;
      stream->write_lock_offset += nbytes;
      ptr = (char *) ptr + nbytes;
    } while (remaining_bytes > 0 &&
             (poll_rc = safe_poll(&poll_out, 1, stream->io_timeout_ms, stream->type)) == 1 &&
             poll_out.revents == POLLOUT);

    if (remaining_bytes == 0)
      return size;

    set_poll_status(stream, poll_rc, poll_out.revents);
    debug_print("error in direct write -- %s", bufio_status_str(stream));

    return size - remaining_bytes;
  }

  // Write buffer and data with one call
  debug_print("scattered write");
  struct iovec write_vec[2];
  write_vec[0].iov_base = stream->output_buffer_base;
  write_vec[0].iov_len = stream->output_buffer_tail;
  write_vec[1].iov_base = (void *) ptr;
  write_vec[1].iov_len = size;

  int poll_rc = 0;
  size_t output_buffer_head = 0;
  size_t remaining_bytes = stream->output_buffer_tail + size;
  do {
    ssize_t nbytes = writev(stream->fd, write_vec, 2);
    if (nbytes == -1) {
      if (errno == EAGAIN || errno == EINTR)
        continue;

      // Normalize EPIPE to the enum so bufio_status_str() stays locale-independent.
      stream->status = (errno == EPIPE) ? BUFIO_EPIPE : -errno;
      bufio_consume_output(stream, output_buffer_head);
      return (remaining_bytes > size) ? 0 : (size - remaining_bytes);
    }

    assert(nbytes >= 0 && (size_t) nbytes <= remaining_bytes);
    stream->write_lock_offset += nbytes;

    if (nbytes > 0 && write_vec[0].iov_len > 0) {
      // Advance buffer
      size_t nbytes_buf =
          ((size_t) nbytes < stream->output_buffer_tail - output_buffer_head)
              ? (size_t) nbytes
              : (stream->output_buffer_tail - output_buffer_head);
      output_buffer_head += nbytes_buf;
      write_vec[0].iov_base = (char *) write_vec[0].iov_base + nbytes_buf;
      write_vec[0].iov_len = stream->output_buffer_tail - output_buffer_head;
      nbytes -= nbytes_buf;
      remaining_bytes -= nbytes_buf;

      if (write_vec[0].iov_len == 0) {
        // Reset output buffer
        // TODO: Could optimise writev => write after this point -- investigate performance gain
        output_buffer_head = 0;
        stream->output_buffer_tail = 0;
      }
    }

    if (nbytes > 0) {
      write_vec[1].iov_base = (char *) write_vec[1].iov_base + nbytes;
      write_vec[1].iov_len -= nbytes;
      remaining_bytes -= nbytes;
    }
  } while (remaining_bytes > 0 &&
           (poll_rc = safe_poll(&poll_out, 1, stream->io_timeout_ms, stream->type)) == 1 &&
           poll_out.revents == POLLOUT);

  if (remaining_bytes > 0)
    set_poll_status(stream, poll_rc, poll_out.revents);

  bufio_consume_output(stream, output_buffer_head);

  if (remaining_bytes == 0)
    return size;

  debug_print("error in scattered write -- %s", bufio_status_str(stream));

  return (remaining_bytes > size) ? 0 : (size - remaining_bytes);
}


/*=== Function ===============================================================*/

int bufio_flush(bufio_stream *stream)

/*--- Description ------------------------------------------------------------//

Flushes output buffers.

For mem:// target, resets write offset to 0.

//--- Return values ----------------------------------------------------------//

Returns 0 on success. If an error occurs, -1 is returned and the status code
of the stream was set.

//--- Status codes -----------------------------------------------------------//

  BUFIO_TIMEDOUT A write operation or poll timed out.

  BUFIO_EPIPE    The device or socket has been disconnected or an exceptional
                 condition such as a low-level I/O error has occurred on the
                 device or socket.

//----------------------------------------------------------------------------*/

{
  if (stream->type == BUFIO_LISTEN_SOCKET)
    return 0;

  if (stream->type == BUFIO_MEM) {
    stream->mem_offset = 0;
    stream->status = BUFIO_OKAY;
    return 0;
  }

  if (stream->output_buffer_tail == 0) {
    bufio_release_write_lock(stream);
    return 0;
  }

  // Data which has only been buffered so far is not covered by a lock yet
  if (bufio_acquire_write_lock(stream) != 1)
    return -1;

  debug_print("flushing %zu bytes", stream->output_buffer_tail);

  struct pollfd poll_out;
  poll_out.fd = stream->fd;
  poll_out.events = POLLOUT;
  poll_out.revents = 0;

  int poll_rc = 0;
  size_t output_buffer_head = 0;
  do {
    ssize_t nbytes = write(stream->fd,
                           stream->output_buffer_base + output_buffer_head,
                           stream->output_buffer_tail - output_buffer_head);
    if (nbytes == -1) {
      if (errno == EAGAIN || errno == EINTR)
        continue;

      // Normalize EPIPE to the enum so bufio_status_str() stays locale-independent.
      stream->status = (errno == EPIPE) ? BUFIO_EPIPE : -errno;
      bufio_consume_output(stream, output_buffer_head);
      bufio_release_write_lock(stream);
      return -1;
    }

    debug_print("wrote %zu bytes", (size_t) nbytes);
    assert(nbytes >= 0 &&
           (size_t) nbytes <= stream->output_buffer_tail - output_buffer_head);
    output_buffer_head += nbytes;
    stream->write_lock_offset += nbytes;
  } while (output_buffer_head != stream->output_buffer_tail &&
           (poll_rc = safe_poll(&poll_out, 1, stream->io_timeout_ms, stream->type)) == 1 &&
           poll_out.revents == POLLOUT);

  if (output_buffer_head != stream->output_buffer_tail)
    set_poll_status(stream, poll_rc, poll_out.revents);

  bufio_consume_output(stream, output_buffer_head);
  bufio_release_write_lock(stream);

  return (stream->output_buffer_tail == 0) ? 0 : -1;
}


/*=== Function ===============================================================*/

int bufio_sync(bufio_stream *stream)

/*--- Description ------------------------------------------------------------//

Flushes output and kernel buffers. Useful only for files.

//--- Return values ----------------------------------------------------------//

Returns 0 on success. If an error occurs, -1 is returned and errno is set to
indicate the error.

//--- Status codes------------------------------------------------------------//

  BUFIO_TIMEDOUT A write operation or poll timed out.

  BUFIO_EPIPE    The device or socket has been disconnected or an exceptional
                 condition such as a low-level I/O error has occurred on the
                 device or socket.

//----------------------------------------------------------------------------*/

{
  if (bufio_flush(stream) != 0)
    return -1;

  if (stream->type != BUFIO_FILE)
    return 0;

  int status = 0;
  do {
    status = fsync(stream->fd);
  } while (status == -1 && errno == EINTR);

  if (status == -1) {
    stream->status = -errno;
    return -1;
  }

  return 0;
}


/*=== Function ===============================================================*/

int bufio_wait(bufio_stream *stream, int timeout)

/*--- Description ------------------------------------------------------------//

Waits for incoming data and checks the status of the stream. This function is
useful in case the coarse timeout set for I/O operations is not sufficient for
fine grained waiting and polling or to wait for new data after end-of-file has
been reached.

If timeout is greater than zero, it specifies a maximum interval (in
milliseconds) to wait for data to arrive. If timeout is 0, then bufio_wait()
will return without blocking -- use this to quickly check for data in the
input buffers. If the value of timeout is -1, the poll blocks indefinitely.

//--- Return values ----------------------------------------------------------//

-1 the connection is broken
 0 no input data is present within the given timeout (BUFIO_TIMEDOUT or
   BUFIO_EOF is set)
 1 input data is present

//--- Status codes -----------------------------------------------------------//

  BUFIO_TIMEDOUT A read operation or poll timed out.

  BUFIO_EOF      Reached end-of-file: regular files, a named pipe (FIFO)
                 with no writer attached, or stdin backed by a file or device.
                 Waiting again is useful for FIFOs, where a writer may still
                 attach.

  BUFIO_EPIPE    The writer of an anonymous pipe hung up, the peer shut
                 down the socket connection, or an exceptional condition
                 such as a low-level I/O error has occurred on the device
                 or socket.

//----------------------------------------------------------------------------*/
{
  if (stream->type == BUFIO_LISTEN_SOCKET) {
    int rc = accept_socket(stream, timeout, NULL);
    if (rc < 1)  // timeout or error
      return rc;

    // Connection has been established for the first time, continue with normal wait logic
    stream->type = BUFIO_SOCKET;
  }

  if (stream->type == BUFIO_MEM) {
    if ((stream->mode & O_ACCMODE) == O_RDONLY
        && stream->mem_offset < stream->mem_size)
      return 1;

    // Write-only or fully read mem
    stream->status = BUFIO_EOF;
    return 0;
  }

  // Check buffer
  if (stream->input_buffer_fill > 0)
    return 1;  // Data present

  if (stream->mode & O_WRONLY)
    return 0;

  // Try non-blocking read
  assert(stream->input_buffer_size > 0 &&
         stream->input_buffer_size - stream->input_buffer_tail > 0);

  struct timespec deadline = { 0, 0 };
  if (timeout > 0) {
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline = timespec_add_ms(deadline, timeout);
  }

  int polled = 0;  // poll() has reported POLLIN
  size_t read_size = stream->input_buffer_size - stream->input_buffer_tail;
  while (1) {
    if (bufio_try_read_lock(stream, read_size) != 1) {
      int rc = bufio_acquire_read_lock(stream, 1, timeout);
      if (rc != 1)
        return rc;

      read_size = 1;
    }

    ssize_t nbytes = read(stream->fd, stream->input_buffer_base + stream->input_buffer_tail,
                          read_size);

    int read_errno = errno;  // Store errno before calling bufio_release_read_lock
    if (nbytes > 0)
      stream->read_lock_offset += nbytes;  // Unlock has to include the bytes read
    bufio_release_read_lock(stream);

    if (nbytes > 0) {
      // Read successful: advance pointer
      debug_print("read %zu bytes", (size_t) nbytes);
      stream->input_buffer_tail += nbytes;
      stream->input_buffer_fill += nbytes;
      return 1;  // Data present
    }

    if (nbytes == -1 && read_errno != EAGAIN && read_errno != EINTR) {
      stream->status = -read_errno;
      return -1;  // Stream error
    }

    // A 0-byte read on a socket means the peer shut down
    if (nbytes == 0 && stream->type == BUFIO_SOCKET) {
      stream->status = BUFIO_EPIPE;
      return -1;  // Stream error
    }

    // A 0-byte read on a pipe means the writer hung up (EPIPE), unless the
    // fd is file/device-backed (see fd_is_file_or_dev), in which case it is
    // EOF and falls through to the handling below
    if (nbytes == 0 && stream->type == BUFIO_PIPE &&
        !fd_is_file_or_dev(stream->fd)) {
      stream->status = BUFIO_EPIPE;
      return -1;  // Stream error
    }

    if (timeout == 0 || (polled && nbytes == 0)) {
      stream->status = (nbytes == 0) ? BUFIO_EOF : BUFIO_TIMEDOUT;

      debug_print("no data, skipping poll (nbytes: %zi, read_errno: %i - %s)", nbytes, read_errno, strerror(read_errno));
      return 0;  // No data present
    }

    if (nbytes == -1) {
      assert(stream->type != BUFIO_FILE && stream->type != BUFIO_LOCKEDFILE);

      // Poll for incoming data (with protection from external signals)
      debug_print("poll");
      struct pollfd poll_in;
      poll_in.fd = stream->fd;
      poll_in.events = POLLIN;
      poll_in.revents = 0;

      int rc = safe_poll(&poll_in, 1, timeout, stream->type);
      if (rc != 1 || !(poll_in.revents & POLLIN)) {
        set_poll_status(stream, rc, poll_in.revents);
        return (rc == 0) ? 0 : -1;  // Timeout or stream error
      }

      // Data could be present, but only a call to read() tells us if this is
      // true (TCP hangup, or another reader was faster). In the latter case,
      // continue to wait for the rest of the timeout.
      polled = 1;
      if (timeout > 0) {
        long remaining_ms = ms_until_deadline(&deadline);
        timeout = (remaining_ms > 0) ? (int) remaining_ms : 0;
      }
      continue;
    }

    // Reached end-of-file; poll won't work in this case, so sleep and retry
    // non-blocking read
    // TODO: Protect from signals and measure actual sleep time
    // TODO: Wait for SIGIO instead of sleeping?
    if (timeout < 0) {
      sleep_msec(50);  // blocking wait: sleep without decrementing
    } else if (timeout > 50) {
      sleep_msec(50);
      timeout -= 50;
    } else {
      sleep_msec(timeout);
      timeout = 0;
    }
  }
}


/*=== Function ===============================================================*/

int bufio_close(bufio_stream *stream)

/*--- Description ------------------------------------------------------------//

Flushes buffers, closes the current stream, and frees stream and the
associated buffers.

//--- Return values ----------------------------------------------------------//

Returns 0 on success. If an error occurs, -1 is returned and errno is set to
indicate the error. See the documentation of close(2) and bufio_flush for a
list of possible error codes.

//----------------------------------------------------------------------------*/

{
  if (!stream)
    return 0;

  // Flush buffers first: the stream may still be non-blocking here, so a
  // stalled reader fails (rather than blocking forever) honoring the
  // timeout set with bufio_timeout().
  int retval = 0;
  if (stream->type != BUFIO_MEM) {
    if (bufio_flush(stream) != 0)
      retval = -1;

    // Restore stdio flags saved at open ("-" streams only; saved_fl is -1
    // otherwise). Must run after the flush above and before close() below;
    // the dup'd fd shares the open-file description with the standard stream.
    if (stream->saved_fl != -1) {
      fcntl(stream->fd, F_SETFL, stream->saved_fl);
      stream->saved_fl = -1;
    }

    // close() runs even if the flush failed: leaking the fd would keep a
    // downstream reader from ever seeing EOF.
    if (close(stream->fd) != 0)
      retval = -1;
  }

  // Free buffers
  if (stream->input_buffer_base)
    free(stream->input_buffer_base);

  if (stream->output_buffer_base)
    free(stream->output_buffer_base);

  // Free structure
  free(stream);

  return retval;
}


/*=== Function ===============================================================*/

int bufio_timeout(bufio_stream *stream, int msec)

/*--- Description ------------------------------------------------------------//

Sets the timeout for poll and I/O operations. Newly opened streams start
with -1 (block indefinitely) for all stream types. If timeout is greater than zero,
it specifies a maximum interval (in milliseconds) to wait for poll and I/O
operations. If timeout is zero, then poll and I/O operations will return
without blocking. If the value of timeout is -1, poll and I/O operations block
indefinitely.

//--- Return values ----------------------------------------------------------//

Returns the previously set timeout.

//----------------------------------------------------------------------------*/
{
  // Set default timeout for polls
  int old_msec = stream->io_timeout_ms;
  stream->io_timeout_ms = msec;

  return old_msec;
}


/*=== Function ===============================================================*/

int bufio_type(bufio_stream *stream)

/*--- Description ------------------------------------------------------------//

Returns the type of stream. Use bufio_type_str to obtain a human-readable
string.

//--- Return values ----------------------------------------------------------//

BUFIO_FILE          File
BUFIO_PIPE          Standard stream
BUFIO_SOCKET        Socket
BUFIO_LOCKEDFILE    Locked file
BUFIO_FIFO          FIFO
BUFIO_LISTEN_SOCKET Unaccepted serving socket
BUFIO_MEM           Memory

//----------------------------------------------------------------------------*/

{
  if (!stream)
    return BUFIO_INVALID_TYPE;
  return stream->type;
}

/*=== Function ===============================================================*/

const char *bufio_type_str(bufio_stream *stream)

/*--- Description ------------------------------------------------------------//

Returns a description of the type of stream.

//----------------------------------------------------------------------------*/

{
  switch (bufio_type(stream)) {
    case BUFIO_INVALID_TYPE :  return "invalid";
    case BUFIO_SOCKET :        return "socket";
    case BUFIO_FILE :          return "file";
    case BUFIO_LOCKEDFILE :    return "lockedfile";
    case BUFIO_PIPE :          return "pipe";
    case BUFIO_FIFO :          return "fifo";
    case BUFIO_LISTEN_SOCKET : return "serve";
    case BUFIO_MEM :           return "mem";
    default:                   return "unknown";
  }
}


/*=== Function ===============================================================*/

int bufio_status(bufio_stream *stream)

/*--- Description ------------------------------------------------------------//

Returns the status of stream.

//--- Return values ----------------------------------------------------------//

BUFIO_OKAY (0) No error
BUFIO_TIMEDOUT Poll or I/O operation timed out
BUFIO_EOF      Reached end-of-file
BUFIO_NOSPACE  Not enough space available to complete write operation.
BUFIO_EPIPE    I/O error occured

//----------------------------------------------------------------------------*/

{
  return (!stream || stream->status < 0) ? BUFIO_EPIPE : stream->status;
}


/*=== Function ===============================================================*/

const char *bufio_status_str(bufio_stream *stream)

/*--- Description ------------------------------------------------------------//

Returns a description of the status of stream.

//----------------------------------------------------------------------------*/

{
  if (!stream)
    return "closed";

  if (stream->status == BUFIO_EPIPE)
    return "broken pipe";

  if (stream->status < 0)
    return strerror(-stream->status);
  else switch (stream->status) {
    case BUFIO_OKAY:     return "okay";
    case BUFIO_TIMEDOUT: return "timeout";
    case BUFIO_EOF:      return "end-of-file";
    case BUFIO_NOSPACE:  return "no space available";
    default:             return "unknown error";
  }
}


/*=== Function ===============================================================*/

int bufio_fileno(bufio_stream *stream)

/*--- Description ------------------------------------------------------------//

Returns the associated file descriptor of stream.

//----------------------------------------------------------------------------*/

{
  return stream->fd;
}


/*=== Function ===============================================================*/

int bufio_clear_status(bufio_stream *stream)

/*--- Description ------------------------------------------------------------//

Clears the status of stream.

//--- Return values ----------------------------------------------------------//

Returns BUFIO_OKAY.

//----------------------------------------------------------------------------*/

{
  return (stream->status = BUFIO_OKAY);
}


/*=== Function ===============================================================*/

int bufio_set_mem_field(bufio_stream *stream, char* mem_addr, size_t mem_size)

/*--- Description ------------------------------------------------------------//

Set the memory address and size if the mem:// peer has been used.
Resets the stream status to BUFIO_OKAY.
It is up to the user to set a valid address and size.

//--- Return values ----------------------------------------------------------//

Returns 0 on success.
Returns 1 if bufio_open was not opened using the mem:// interface.

//----------------------------------------------------------------------------*/

{
  debug_print("stream %p, type %d addr %p size %zu mode %d", (void*)stream, stream->type, (void*)mem_addr, mem_size, (stream->mode & O_ACCMODE));
  if (stream->type != BUFIO_MEM) {
    return 1;
  }
  stream->status = BUFIO_OKAY;
  stream->mem_addr = mem_addr;
  stream->mem_size = mem_size;
  stream->mem_offset = 0;
  return 0;
}
