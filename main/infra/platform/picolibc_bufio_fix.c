#include <sdkconfig.h>

#if CONFIG_LIBC_PICOLIBC
#include <stdio-bufio.h>

int __real___bufio_put(char c, FILE *f);

/*
 * ESP-IDF 6.1 picolibc tinystdio workaround:
 * fwrite() can fill bf->buf to bf->len == bf->size without flushing on its
 * final byte, whereas __bufio_put() writes bf->buf[bf->len++] = c before
 * checking bf->len >= bf->size, overflowing bf->buf by 1 byte into the next
 * TLSF heap block header whenever fwrite() is followed by fputc/fputs/fprintf.
 */
int __wrap___bufio_put(char c, FILE *f) {
    struct __file_bufio *bf = (struct __file_bufio *)f;
    if (bf != NULL && bf->dir == __SWR && bf->buf != NULL && bf->size > 0 && bf->len >= bf->size) {
        if (__bufio_flush_locked(f) < 0) {
            return _FDEV_ERR;
        }
    }
    return __real___bufio_put(c, f);
}
#endif
