// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// afp_limits.h
// The host-path ceiling the AFP server's stores size their buffers by: the
// host's PATH_MAX, or 4096 where <limits.h> has none.  One fallback, where
// six files each carried their own.

#ifndef GS_NETWORK_AFP_LIMITS_H
#define GS_NETWORK_AFP_LIMITS_H

#include <limits.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#endif // GS_NETWORK_AFP_LIMITS_H
