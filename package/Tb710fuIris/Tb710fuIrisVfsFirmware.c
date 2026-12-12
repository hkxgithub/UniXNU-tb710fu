// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lenovo TB710FU signed SM8650 IRIS33 VPU firmware VFS reader.
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/sysctl.h>
#include <IOKit/IOLib.h>
#include <libkern/crypto/sha2.h>
#include "QcomMdt.h"
#include "Tb710fuIrisVfsFirmware.h"

static int read_image(void *ctx, uint64_t offset, void *dest, size_t size)
{
    if (offset > TB710FU_IRIS_FILE_BYTES || size > TB710FU_IRIS_FILE_BYTES - offset) return EINVAL;
    memcpy(dest, (uint8_t *)ctx + offset, size);
    return 0;
}

int tb710fu_iris_read_vfs_firmware(struct Tb710fuIrisVfsFirmware *fw)
{
    static const uint8_t expected[] = TB710FU_IRIS_SHA256;
    vnode_t root = vfs_rootvnode();
    if (!root) return EAGAIN;
    vnode_put(root);
    vnode_t vnode = NULLVP;
    vfs_context_t ctx = vfs_context_kernel();
    int error = vnode_open(TB710FU_IRIS_VFS_PATH, FREAD, 0, 0, &vnode, ctx);
    if (error) return error;
    struct vnode_attr attr;
    VATTR_INIT(&attr);
    VATTR_WANTED(&attr, va_data_size);
    error = vnode_getattr(vnode, &attr, ctx);
    if (!error && (vnode_vtype(vnode) != VREG || !VATTR_IS_SUPPORTED(&attr, va_data_size) ||
                   attr.va_data_size != TB710FU_IRIS_FILE_BYTES)) error = EFTYPE;
    if (!error) {
        fw->file = IOMallocData(TB710FU_IRIS_FILE_BYTES);
        if (!fw->file) error = ENOMEM;
    }
    if (!error) {
        int resid = (int)TB710FU_IRIS_FILE_BYTES;
        error = vn_rdwr(UIO_READ, vnode, (caddr_t)fw->file, (int)TB710FU_IRIS_FILE_BYTES, 0, UIO_SYSSPACE,
                        IO_NOAUTH, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
        if (!error && resid) error = EIO;
    }
    vnode_close(vnode, FREAD, ctx);
    if (error) return error;
    SHA256_CTX hash;
    uint8_t digest[32];
    SHA256_Init(&hash);
    SHA256_Update(&hash, fw->file, TB710FU_IRIS_FILE_BYTES);
    SHA256_Final(digest, &hash);
    if (memcmp(expected, digest, sizeof(digest))) return EFTYPE;
    if (qcom_mdt_parse(&fw->image, TB710FU_IRIS_FILE_BYTES, read_image, fw->file) || !fw->image.relocatable ||
        qcom_mdt_span(&fw->image) > TB710FU_IRIS_REGION_BYTES) return EINVAL;
    for (unsigned i = 0; i < fw->image.count; ++i) {
        if (!fw->image.segment[i].load) continue;
        const QcomMdtSegment *seg = &fw->image.segment[i];
        if (seg->file_size && (seg->file_offset > TB710FU_IRIS_FILE_BYTES ||
            seg->file_size > TB710FU_IRIS_FILE_BYTES - seg->file_offset)) return EFTYPE;
        if (qcom_mdt_place(&fw->image, i, TB710FU_IRIS_REGION_BASE, TB710FU_IRIS_REGION_BYTES, &fw->offsets[i])) return EINVAL;
        ++fw->loads;
    }
    fw->metadata_bytes = qcom_mdt_metadata_size(&fw->image);
    if (!fw->metadata_bytes || fw->metadata_bytes > TB710FU_IRIS_FILE_BYTES) return EFTYPE;
    fw->metadata = IOMallocData(fw->metadata_bytes);
    if (!fw->metadata) return ENOMEM;
    return qcom_mdt_metadata(&fw->image, read_image, fw->file, fw->metadata, fw->metadata_bytes) ? EINVAL : 0;
}

void tb710fu_iris_release_vfs_firmware(struct Tb710fuIrisVfsFirmware *fw)
{
    if (fw->metadata) IOFreeData(fw->metadata, fw->metadata_bytes);
    if (fw->file) IOFreeData(fw->file, TB710FU_IRIS_FILE_BYTES);
    bzero(fw, sizeof(*fw));
}

extern unsigned tb710fu_iris33_report(char *dst, size_t size);
extern int tb710fu_iris33_trigger(int start);

static int iris33_status_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp; (void)arg1; (void)arg2;
    char buf[768];
    buf[0] = '\0';
    (void)tb710fu_iris33_report(buf, sizeof(buf));
    return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

static int iris33_start_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp; (void)arg1; (void)arg2;
    int val = tb710fu_iris33_trigger(0);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (!err && req->newptr && val) {
        (void)tb710fu_iris33_trigger(1);
    }
    return err;
}

SYSCTL_PROC(_hw, OID_AUTO, tb710fu_iris33_status,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, iris33_status_sysctl, "A", "TB710FU SM8650 Iris33 video decoder status");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_iris33_start,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, iris33_start_sysctl, "I", "Trigger TB710FU Iris33 video decoder bring-up on demand");
