/*
 * witnessd: serve silicon-witness evidence as a QNX resource manager.
 *
 *   witnessd [-p /dev/silicon-witness]      (run as root)
 *   cat /dev/silicon-witness > report.json
 *
 * The first read after each open() takes a fresh measurement; the report is
 * kept with that open file (its OCB) until it is closed, so a reader never
 * sees a cached or shared report. Reads continue from the reader's own
 * offset. The file is not seekable (lseek gives ESPIPE): its size is not
 * known until it has been measured.
 *
 * The dispatch loop is single-threaded on purpose. A measurement times the
 * caches and the timer, so two running at once would disturb each other.
 * QNX message passing queues the second reader until the first finishes.
 *
 * The path is mode 0400: a measurement briefly runs a SCHED_FIFO thread,
 * so starting one is a privileged action on a control system.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#define _QNX_SOURCE 1
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

struct witness_ocb;
#define IOFUNC_OCB_T struct witness_ocb
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/resmgr.h>

#include "witness.h"

struct witness_ocb {
    iofunc_ocb_t hdr; /* must be first */
    char *report;     /* this open's measurement, made on the first read */
    size_t len;
};

static IOFUNC_OCB_T *ocb_calloc(resmgr_context_t *ctp, iofunc_attr_t *attr) {
    (void)ctp; (void)attr;
    return calloc(1, sizeof(IOFUNC_OCB_T));
}

static void ocb_free(IOFUNC_OCB_T *ocb) {
    free(ocb->report);
    free(ocb);
}

/* Measure into memory. Returns 0, or an errno value. */
static double mono_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static int measure(resmgr_context_t *ctp, IOFUNC_OCB_T *ocb) {
    double t0 = mono_s();
    int rc = witness_report_mem(&ocb->report, &ocb->len);
    /* One line per measurement: who asked, and when it ran (monotonic). */
    fprintf(stderr, "witnessd: measured for pid %d: %.3f..%.3f s (%s)\n",
            (int)ctp->info.pid, t0, mono_s(), rc == 0 ? "ok" : "measurement failed");
    return rc == 0 ? 0 : EIO;
}

static int io_lseek(resmgr_context_t *ctp, io_lseek_t *msg, IOFUNC_OCB_T *ocb) {
    (void)ctp; (void)msg; (void)ocb;
    return ESPIPE;
}

static int io_read(resmgr_context_t *ctp, io_read_t *msg, IOFUNC_OCB_T *ocb) {
    int status = iofunc_read_verify(ctp, msg, &ocb->hdr, NULL);
    if (status != EOK) return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;

    /* Measure on the first read rather than in open(), so open() stays fast
       and a client that opens and closes without reading costs nothing. */
    if (!ocb->report && (status = measure(ctp, ocb)) != 0) return status;

    off_t off = ocb->hdr.offset;
    size_t left = off < (off_t)ocb->len ? ocb->len - (size_t)off : 0;
    size_t n = left < msg->i.nbytes ? left : msg->i.nbytes;
    _IO_SET_READ_NBYTES(ctp, n);
    if (n == 0) return _RESMGR_NPARTS(0);
    SETIOV(ctp->iov, ocb->report + off, n);
    ocb->hdr.offset += n;
    ocb->hdr.attr->flags |= IOFUNC_ATTR_ATIME;
    return _RESMGR_NPARTS(1);
}

int main(int argc, char **argv) {
    const char *path = "/dev/silicon-witness";
    int c;
    while ((c = getopt(argc, argv, "p:")) != -1) {
        if (c == 'p') path = optarg;
        else {
            fprintf(stderr, "usage: %s [-p path]\n", argv[0]);
            return 2;
        }
    }

    dispatch_t *dpp = dispatch_create();
    if (!dpp) { perror("dispatch_create"); return 1; }

    static resmgr_connect_funcs_t connect_funcs;
    static resmgr_io_funcs_t io_funcs;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs, _RESMGR_IO_NFUNCS, &io_funcs);
    io_funcs.read = io_read;
    io_funcs.lseek = io_lseek;

    static iofunc_funcs_t ocb_funcs = {.nfuncs = _IOFUNC_NFUNCS, .ocb_calloc = ocb_calloc, .ocb_free = ocb_free};
    static iofunc_mount_t mount = {.funcs = &ocb_funcs};
    static iofunc_attr_t attr;
    iofunc_attr_init(&attr, S_IFNAM | 0400, NULL, NULL);
    attr.mount = &mount;

    resmgr_attr_t rattr = {.nparts_max = 1, .msg_max_size = 2048};
    if (resmgr_attach(dpp, &rattr, path, _FTYPE_ANY, 0, &connect_funcs, &io_funcs, &attr) == -1) {
        fprintf(stderr, "resmgr_attach %s: %s (needs root)\n", path, strerror(errno));
        return 1;
    }

    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    if (!ctp) { perror("dispatch_context_alloc"); return 1; }
    fprintf(stderr, "witnessd: serving %s\n", path);
    for (;;) {
        if (!(ctp = dispatch_block(ctp))) { perror("dispatch_block"); return 1; }
        dispatch_handler(ctp);
    }
}
