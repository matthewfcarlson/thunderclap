/* <sys/uio.h> for the Windows app (wwin1): only struct iovec; nothing in the runner calls readv / writev. */
#pragma once
#include <stddef.h>
struct iovec { void* iov_base; size_t iov_len; };
