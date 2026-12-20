BHOP_RT_WEAK int bhop_io_kind(int code)
{
    enum { NOT_FOUND, PERMISSION_DENIED, ALREADY_EXISTS, UNEXPECTED_EOF, INVALID_DATA, BROKEN_PIPE,
           CONNECTION_REFUSED, CONNECTION_RESET, ADDR_IN_USE, ADDR_NOT_AVAILABLE, HOST_UNREACHABLE,
           INVALID_INPUT, INVALID_NAME, TOO_LARGE, CANCELLED, TIMED_OUT, IS_DIRECTORY,
           NOT_DIRECTORY, OTHER };
    switch (code) {
    case ENOENT: return NOT_FOUND;
    case EACCES: case EPERM: return PERMISSION_DENIED;
    case EEXIST: return ALREADY_EXISTS;
    case EPIPE: return BROKEN_PIPE;
    case ECONNREFUSED: return CONNECTION_REFUSED;
    case ECONNRESET: return CONNECTION_RESET;
    case EADDRINUSE: return ADDR_IN_USE;
    case EADDRNOTAVAIL: return ADDR_NOT_AVAILABLE;
    case EHOSTUNREACH: case ENETUNREACH: return HOST_UNREACHABLE;
    case EINVAL: case ENAMETOOLONG: return INVALID_INPUT;
    case EFBIG: return TOO_LARGE;
    case ETIMEDOUT: return TIMED_OUT;
    case ECANCELED: return CANCELLED;   /* the runtime's cancelled waits (fd_rw) */
    case EISDIR: return IS_DIRECTORY;
    case ENOTDIR: return NOT_DIRECTORY;
    default: return OTHER;
    }
}
