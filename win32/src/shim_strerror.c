/*
 * shim_strerror.c - エラー番号の文言
 *
 * MSVCRT の strerror() は、ソケット関係など 100 番以降の番号に "Unknown error" を返す。文言は glibc に合わせる。
 */
#include "winzsh_socket_rpc.h"

static const struct { int num; const char *text; } s_messages[] = {
    { ENOMEM,          "Cannot allocate memory" },     /* MSVCRT の文言は、ディスクの不足と紛らわしい */
    { ETXTBSY,         "Text file busy" },
    { EADDRINUSE,      "Address already in use" },
    { EADDRNOTAVAIL,   "Cannot assign requested address" },
    { EAFNOSUPPORT,    "Address family not supported by protocol" },
    { EALREADY,        "Operation already in progress" },
    { EBADMSG,         "Bad message" },
    { ECANCELED,       "Operation canceled" },
    { ECONNABORTED,    "Software caused connection abort" },
    { ECONNREFUSED,    "Connection refused" },
    { ECONNRESET,      "Connection reset by peer" },
    { EDESTADDRREQ,    "Destination address required" },
    { EDQUOT,          "Disk quota exceeded" },
    { EHOSTUNREACH,    "No route to host" },
    { EIDRM,           "Identifier removed" },
    { EINPROGRESS,     "Operation now in progress" },
    { EISCONN,         "Transport endpoint is already connected" },
    { ELOOP,           "Too many levels of symbolic links" },
    { EMSGSIZE,        "Message too long" },
    { ENETDOWN,        "Network is down" },
    { ENETRESET,       "Network dropped connection on reset" },
    { ENETUNREACH,     "Network is unreachable" },
    { ENOBUFS,         "No buffer space available" },
    { ENODATA,         "No data available" },
    { ENOLINK,         "Link has been severed" },
    { ENOMSG,          "No message of desired type" },
    { ENOPROTOOPT,     "Protocol not available" },
    { ENOSR,           "Out of streams resources" },
    { ENOSTR,          "Device not a stream" },
    { ENOTCONN,        "Transport endpoint is not connected" },
    { ENOTRECOVERABLE, "State not recoverable" },
    { ENOTSOCK,        "Socket operation on non-socket" },
    { ENOTSUP,         "Operation not supported" },
    { EOPNOTSUPP,      "Operation not supported" },
    { EOVERFLOW,       "Value too large for defined data type" },
    { EOWNERDEAD,      "Owner died" },
    { EPROTO,          "Protocol error" },
    { EPROTONOSUPPORT, "Protocol not supported" },
    { EPROTOTYPE,      "Protocol wrong type for socket" },
    { ESTALE,          "Stale file handle" },
    { ETIME,           "Timer expired" },
    { ETIMEDOUT,       "Connection timed out" },
};

char *wzsh_strerror(int num) {
    for (size_t i = 0; i < sizeof(s_messages) / sizeof(s_messages[0]); i++) {
        if (s_messages[i].num == num) return (char *)(uintptr_t)s_messages[i].text;
    }
    return strerror(num);
}

/* Winsock のエラー番号を errno の値にする */
int wzsh_wsa_err_to_errno(int err) {
    switch (err) {
    case 0:                      return 0;
    case WSAEINTR:               return EINTR;
    case WSAEBADF:               return EBADF;
    case WSAEACCES:              return EACCES;
    case WSAEFAULT:              return EFAULT;
    case WSAEINVAL:              return EINVAL;
    case WSAEMFILE:              return EMFILE;
    case WSAEWOULDBLOCK:         return EAGAIN;
    case WSAEINPROGRESS:         return EINPROGRESS;
    case WSAEALREADY:            return EALREADY;
    case WSAENOTSOCK:            return ENOTSOCK;
    case WSAEDESTADDRREQ:        return EDESTADDRREQ;
    case WSAEMSGSIZE:            return EMSGSIZE;
    case WSAEPROTOTYPE:          return EPROTOTYPE;
    case WSAENOPROTOOPT:         return ENOPROTOOPT;
    case WSAEPROTONOSUPPORT:     return EPROTONOSUPPORT;
    case WSAEOPNOTSUPP:          return EOPNOTSUPP;
    case WSAEAFNOSUPPORT:        return EAFNOSUPPORT;
    case WSAEADDRINUSE:          return EADDRINUSE;
    case WSAEADDRNOTAVAIL:       return EADDRNOTAVAIL;
    case WSAENETDOWN:            return ENETDOWN;
    case WSAENETUNREACH:         return ENETUNREACH;
    case WSAENETRESET:           return ENETRESET;
    case WSAECONNABORTED:        return ECONNABORTED;
    case WSAECONNRESET:          return ECONNRESET;
    case WSAENOBUFS:             return ENOBUFS;
    case WSAEISCONN:             return EISCONN;
    case WSAENOTCONN:            return ENOTCONN;
    case WSAETIMEDOUT:           return ETIMEDOUT;
    case WSAECONNREFUSED:        return ECONNREFUSED;
    case WSAENAMETOOLONG:        return ENAMETOOLONG;
    case WSAEHOSTDOWN:
    case WSAEHOSTUNREACH:        return EHOSTUNREACH;
    case WSASYSNOTREADY:
    case WSAVERNOTSUPPORTED:
    case WSAEPROVIDERFAILEDINIT: return ENETDOWN;
    default:                     return EIO;
    }
}
