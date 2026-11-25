// SPDX-License-Identifier: GPL-2.0
/*
 * UFS_IOCTL_RPMB, the RPMB ioctl of the MediaTek 4.14 kernels ("MTK PATCH"
 * ufshcd_ioctl() and ufshcd_rpmb_security_out()/_in() in
 * drivers/scsi/ufs/ufshcd.c, ufs_mtk_ioctl_rpmb() in ufs-mtk.c there).
 *
 * The Microtrust TEE daemon (libteei_daemon_vfs.so) does the RPMB accesses
 * of the TEE through it, on a UFS LU block device: three rpmb_cmd (request,
 * result request, response), each a list of RPMB frames that go to the RPMB
 * well known LU, with SECURITY PROTOCOL OUT when RPMB_F_WRITE is set and
 * SECURITY PROTOCOL IN otherwise. The frames are passed through as they
 * are; the RPMB protocol (and its MAC) is between the TEE and the device.
 *
 * 4.14 kept the RPMB W-LU in the hba (sdev_ufs_rpmb) and its
 * bRPMB_ReadWriteSize in the RPMB class device (ufshcd_rpmb_add()). Here
 * the W-LU that ufshcd_scsi_add_wlus() adds is looked up on the host, and
 * the size read from the geometry descriptor on first use.
 */

#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/unaligned.h>
#include <scsi/scsi.h>
#include <scsi/scsi_dbg.h>
#include <scsi/scsi_device.h>
#include <scsi/scsi_eh.h>
#include <scsi/scsi_host.h>
#include <ufs/ufs_quirks.h>

#include "ufshcd-priv.h"

/* include/scsi/ufs/ufs-mtk-ioctl.h of 4.14 */
#define UFS_IOCTL_RPMB			0x5391

/* include/uapi/linux/rpmb.h and include/linux/rpmb.h of 4.14 */
#define RPMB_F_WRITE			BIT(0)
#define RPMB_FRAME_SIZE			512	/* struct rpmb_frame */

struct ufs_mtk_rpmb_cmd {			/* struct rpmb_cmd */
	u32 flags;
	u32 nframes;
	void __user *frames __aligned(8);
};

#define UFS_MTK_RPMB_NCMDS		3

#define SEC_PROTOCOL_UFS		0xEC
#define SEC_SPECIFIC_UFS_RPMB		0x0001

#define SEC_PROTOCOL_CMD_SIZE		12
#define SEC_PROTOCOL_RETRIES		3
#define SEC_PROTOCOL_RETRIES_ON_RESET	10
#define SEC_PROTOCOL_TIMEOUT		msecs_to_jiffies(30000)

/*
 * UFS_DEVICE_QUIRK_LIMITED_RPMB_MAX_RW_SIZE of 4.14, set for SK hynix
 * (UFS_ANY_MODEL): UFS_RPMB_DEV_MAX_RW_SIZE_LIMITATION frames at most.
 */
#define UFS_MTK_RPMB_MAX_RW_SIZE_SKHYNIX	8

/* The 4.14 hba->rpmb_lock: one RPMB command sequence at a time. */
static DEFINE_MUTEX(ufs_mtk_rpmb_lock);
static u8 ufs_mtk_rpmb_rw_size;

static u8 ufs_mtk_rpmb_get_rw_size(struct ufs_hba *hba)
{
	u8 rw_size = READ_ONCE(ufs_mtk_rpmb_rw_size);
	int ret;

	if (rw_size)
		return rw_size;

	ret = ufshcd_read_desc_param(hba, QUERY_DESC_IDN_GEOMETRY, 0,
				     GEOMETRY_DESC_PARAM_RPMB_RW_SIZE,
				     &rw_size, sizeof(rw_size));
	if (ret) {
		dev_warn(hba->dev, "%s: cannot get rpmb rw limit %d\n",
			 dev_name(hba->dev), ret);
		/* fallback to single frame write, read again next time */
		return 1;
	}

	if (hba->dev_info.wmanufacturerid == UFS_VENDOR_SKHYNIX &&
	    rw_size > UFS_MTK_RPMB_MAX_RW_SIZE_SKHYNIX)
		rw_size = UFS_MTK_RPMB_MAX_RW_SIZE_SKHYNIX;

	dev_info(hba->dev, "rpmb rw_size: %d\n", rw_size);
	WRITE_ONCE(ufs_mtk_rpmb_rw_size, rw_size);

	return rw_size;
}

static int ufs_mtk_rpmb_security(struct scsi_device *sdev, bool out,
				 void *frames, u32 cnt)
{
	struct scsi_sense_hdr sshdr = {};
	const struct scsi_exec_args exec_args = {
		.sshdr = &sshdr,
	};
	u32 len = cnt * RPMB_FRAME_SIZE;
	int reset_retries = SEC_PROTOCOL_RETRIES_ON_RESET;
	u8 cmd[SEC_PROTOCOL_CMD_SIZE] = {};
	int ret;

	cmd[0] = out ? SECURITY_PROTOCOL_OUT : SECURITY_PROTOCOL_IN;
	cmd[1] = SEC_PROTOCOL_UFS;
	put_unaligned_be16(SEC_SPECIFIC_UFS_RPMB, cmd + 2);
	cmd[4] = 0;				/* inc_512 bit 7 set to 0 */
	put_unaligned_be32(len, cmd + 6);	/* transfer/allocation length */

	/* Ensure device is resumed before RPMB operation */
	ret = scsi_autopm_get_device(sdev);
	if (ret)
		return ret;

retry:
	ret = scsi_execute_cmd(sdev, cmd,
			       out ? REQ_OP_DRV_OUT : REQ_OP_DRV_IN,
			       frames, len, SEC_PROTOCOL_TIMEOUT,
			       SEC_PROTOCOL_RETRIES, &exec_args);
	/* Device reset might occur several times, give it one more chance */
	if (ret > 0 && scsi_sense_valid(&sshdr) &&
	    sshdr.sense_key == UNIT_ATTENTION && --reset_retries > 0)
		goto retry;

	/* Allow device to be runtime suspended */
	scsi_autopm_put_device(sdev);

	if (ret) {
		dev_err(&sdev->sdev_gendev, "%s: security %s failed with err %0x\n",
			__func__, out ? "out" : "in", ret);
		if (ret > 0 && scsi_sense_valid(&sshdr))
			scsi_print_sense_hdr(sdev, out ? "rpmb: security out" :
					     "rpmb: security in", &sshdr);
	}

	/*
	 * As on 4.14, a SCSI result (> 0) is returned as is: the daemon
	 * only takes a negative return as a failed ioctl and reads the
	 * outcome from the RPMB result frame.
	 */
	return ret;
}

/**
 * ufs_mtk_ioctl_rpmb - perform user rpmb read/write request
 * @hba: per-adapter instance
 * @buf_user: user space buffer for ioctl rpmb_cmd data
 *
 * Expected/Submitted buffer structure is three struct rpmb_cmd. Unlike
 * 4.14, a failed copy from/to user space returns -EFAULT, not the number of
 * bytes left (which the daemon would have taken as a success).
 *
 * Return: 0 for success, negative error code or SCSI result otherwise.
 */
static int ufs_mtk_ioctl_rpmb(struct ufs_hba *hba, void __user *buf_user)
{
	struct ufs_mtk_rpmb_cmd cmd[UFS_MTK_RPMB_NCMDS];
	struct scsi_device *sdev;
	u8 *frame_buf, *frames;
	u32 nframes = 0;
	size_t size;
	u8 rw_size;
	int ret;
	int i;

	/* The RPMB W-LU, added by ufshcd_scsi_add_wlus() */
	sdev = scsi_device_lookup(hba->host, 0, 0,
			ufshcd_upiu_wlun_to_scsi_wlun(UFS_UPIU_RPMB_WLUN));
	if (!sdev) {
		dev_info(hba->dev, "%s: failed get rpmb device\n", __func__);
		return -ENODEV;
	}
	if (!scsi_device_online(sdev)) {
		ret = -ENODEV;
		goto out_put;
	}

	/* Get cmd params from user buffer */
	if (copy_from_user(cmd, buf_user, sizeof(cmd))) {
		ret = -EFAULT;
		goto out_put;
	}

	/* Check number of rpmb frames */
	rw_size = ufs_mtk_rpmb_get_rw_size(hba);
	for (i = 0; i < UFS_MTK_RPMB_NCMDS; i++) {
		if (cmd[i].nframes > rw_size) {
			dev_info(hba->dev,
				 "%s: number of rpmb frames %u exceeds limit %d\n",
				 __func__, cmd[i].nframes, rw_size);
			ret = -EINVAL;
			goto out_put;
		}
		nframes += cmd[i].nframes;
	}

	/* Prepare frame buffer */
	frame_buf = kcalloc(nframes, RPMB_FRAME_SIZE, GFP_KERNEL);
	if (!frame_buf) {
		ret = -ENOMEM;
		goto out_put;
	}
	frames = frame_buf;

	/*
	 * Send all command one by one.
	 * Use rpmb lock to prevent other rpmb read/write threads cut in line.
	 * Use mutex not spin lock because in/out function might sleep.
	 */
	ret = 0;
	mutex_lock(&ufs_mtk_rpmb_lock);
	for (i = 0; i < UFS_MTK_RPMB_NCMDS; i++) {
		if (cmd[i].nframes == 0)
			break;

		/* Get frames from user buffer */
		size = (size_t)cmd[i].nframes * RPMB_FRAME_SIZE;
		if (copy_from_user(frames, cmd[i].frames, size)) {
			ret = -EFAULT;
			break;
		}

		/* Do rpmb in out */
		ret = ufs_mtk_rpmb_security(sdev, cmd[i].flags & RPMB_F_WRITE,
					    frames, cmd[i].nframes);
		if (ret)
			break;

		/* Copy frames to user buffer */
		if (!(cmd[i].flags & RPMB_F_WRITE) &&
		    copy_to_user(cmd[i].frames, frames, size)) {
			ret = -EFAULT;
			break;
		}

		frames += size;
	}
	mutex_unlock(&ufs_mtk_rpmb_lock);

	kfree(frame_buf);
out_put:
	scsi_device_put(sdev);
	return ret;
}

/**
 * ufshcd_mtk_ioctl - ufs ioctl callback registered in scsi_host
 * @dev: scsi device the ioctl is issued on
 * @cmd: command opcode
 * @buffer: user space buffer for transferring data
 *
 * Supported commands:
 * UFS_IOCTL_RPMB: RPMB access
 *
 * Return: 0 for success, negative error code or SCSI result otherwise.
 */
int ufshcd_mtk_ioctl(struct scsi_device *dev, unsigned int cmd,
		     void __user *buffer)
{
	struct ufs_hba *hba = shost_priv(dev->host);
	int err;

	if (!buffer) {
		dev_err(hba->dev, "%s: user buffer is NULL\n", __func__);
		return -EINVAL;
	}

	switch (cmd) {
	case UFS_IOCTL_RPMB:
		ufshcd_rpm_get_sync(hba);
		err = ufs_mtk_ioctl_rpmb(hba, buffer);
		ufshcd_rpm_put_sync(hba);
		break;
	default:
		/* What scsi_ioctl() returns for a host without an ioctl */
		err = -EINVAL;
		break;
	}

	return err;
}
