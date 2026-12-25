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
 *
 * /dev/rpmb0 of drivers/char/rpmb/rpmb-mtk.c there is at the end.
 */

#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/random.h>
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

/*
 * /dev/rpmb0, the RPMB device of drivers/char/rpmb/rpmb-mtk.c of 4.14
 * (rpmb_init(), rpmb_fops_ufs on a UFS phone). The vendor init of the
 * Microtrust TEE (microtrust.rc, ro.boot.tee_type=2) hands it to teei_daemon
 * on fs, and the TEE, the gatekeeper TA among others, opens it through tz_vfs
 * and does its RPMB accesses with the RPMB_IOCTL_SOTER_* commands. Without it
 * the gatekeeper TA dies (TEEC_ERROR_TARGET_DEAD) and no lock screen
 * credential is accepted.
 *
 * 4.14 built the command sequences in rpmb_cmd_req() (drivers/char/rpmb/core.c)
 * and sent them through the RPMB class device of the UFS host; here they go
 * to the RPMB W-LU the way UFS_IOCTL_RPMB does, under the same lock. MiTEE
 * (androidboot.tee_type=1, and the default when the bootloader passes none)
 * and Microtrust use the same commands, except for the write counter: MiTEE
 * sends its own request frame and gets the whole response back, Microtrust
 * gets an u32.
 */

/* drivers/char/rpmb/rpmb-mtk.h of 4.14 */
#define RPMB_IOCTL_SOTER_WRITE_DATA	5
#define RPMB_IOCTL_SOTER_READ_DATA	6
#define RPMB_IOCTL_SOTER_GET_CNT	7
#define RPMB_IOCTL_SOTER_GET_WR_SIZE	8
#define RPMB_IOCTL_SOTER_SET_KEY	9

enum {
	RPMB_SUCCESS = 0,
	RPMB_HMAC_ERROR,
	RPMB_RESULT_ERROR,
	RPMB_WC_ERROR,
	RPMB_NONCE_ERROR,
};

/* rpmb-mtk.c of 4.14: an u32 size, then the frames of the command */
#define RPMB_DATA_BUFF_SIZE		(1024 * 24)

/* include/uapi/linux/rpmb.h of 4.14 */
#define RPMB_PROGRAM_KEY		0x1
#define RPMB_GET_WRITE_COUNTER		0x2
#define RPMB_WRITE_DATA			0x3
#define RPMB_READ_DATA			0x4
#define RPMB_RESULT_READ		0x5

struct ufs_mtk_rpmb_frame {		/* struct rpmb_frame */
	u8 stuff[196];
	u8 key_mac[32];
	u8 data[256];
	u8 nonce[16];
	__be32 write_counter;
	__be16 addr;
	__be16 block_count;
	__be16 result;
	__be16 req_resp;
} __packed;

static_assert(sizeof(struct ufs_mtk_rpmb_frame) == RPMB_FRAME_SIZE);

struct ufs_mtk_rpmb_xfer {		/* struct rpmb_cmd */
	bool out;
	void *frames;
	u32 nframes;
};

static struct ufs_hba *ufs_mtk_rpmb_hba;
static struct cdev ufs_mtk_rpmb_cdev;

/* The cmd_seq of the 4.14 UFS RPMB device, under the 4.14 hba->rpmb_lock */
static int ufs_mtk_rpmb_cmd_seq(struct ufs_hba *hba,
				const struct ufs_mtk_rpmb_xfer *xfer, int n)
{
	struct scsi_device *sdev;
	int ret = 0;
	int i;

	sdev = scsi_device_lookup(hba->host, 0, 0,
			ufshcd_upiu_wlun_to_scsi_wlun(UFS_UPIU_RPMB_WLUN));
	if (!sdev)
		return -ENODEV;
	if (!scsi_device_online(sdev)) {
		ret = -ENODEV;
		goto out_put;
	}

	ufshcd_rpm_get_sync(hba);
	mutex_lock(&ufs_mtk_rpmb_lock);
	for (i = 0; i < n && !ret; i++)
		ret = ufs_mtk_rpmb_security(sdev, xfer[i].out, xfer[i].frames,
					    xfer[i].nframes);
	mutex_unlock(&ufs_mtk_rpmb_lock);
	ufshcd_rpm_put_sync(hba);

out_put:
	scsi_device_put(sdev);
	return ret;
}

/* rpmb_request_verify() of 4.14 */
static int ufs_mtk_rpmb_verify(struct ufs_hba *hba,
			       const struct ufs_mtk_rpmb_frame *req, u16 type,
			       u32 nin, u32 nout)
{
	u16 req_type = be16_to_cpu(req->req_resp);
	u16 block_count = be16_to_cpu(req->block_count);

	if (req_type != type ||
	    (type == RPMB_WRITE_DATA &&
	     (block_count > ufs_mtk_rpmb_get_rw_size(hba) ||
	      block_count > nin)) ||
	    (type == RPMB_READ_DATA && block_count > nout)) {
		dev_notice(hba->dev,
			   "rpmb0: bad request 0x%04x (0x%04x), block count %u, %u/%u frames\n",
			   req_type, type, block_count, nin, nout);
		return -EINVAL;
	}

	return 0;
}

/*
 * rpmb_req_write_data_ufs() and ut_rpmb_req_set_key_ufs() of 4.14: the
 * frames, a result read request, the result. The TEE checks the write
 * counter in the first frame, so the result goes there.
 */
static int ufs_mtk_rpmb_soter_write(struct ufs_hba *hba, u8 *frames,
				    u32 nframes, u16 type)
{
	struct ufs_mtk_rpmb_xfer xfer[3];
	struct ufs_mtk_rpmb_frame *res;
	int ret;

	ret = ufs_mtk_rpmb_verify(hba, (void *)frames, type, nframes, 1);
	if (ret)
		return ret;

	res = kzalloc(sizeof(*res), GFP_KERNEL);
	if (!res)
		return -ENOMEM;
	res->req_resp = cpu_to_be16(RPMB_RESULT_READ);

	xfer[0] = (struct ufs_mtk_rpmb_xfer){ true, frames, nframes };
	xfer[1] = (struct ufs_mtk_rpmb_xfer){ true, res, 1 };
	xfer[2] = (struct ufs_mtk_rpmb_xfer){ false, res, 1 };
	ret = ufs_mtk_rpmb_cmd_seq(hba, xfer, ARRAY_SIZE(xfer));

	memcpy(frames, res, RPMB_FRAME_SIZE);
	/* As on 4.14, only programming the key fails on the result */
	if (!ret && type == RPMB_PROGRAM_KEY && res->result)
		ret = RPMB_RESULT_ERROR;

	kfree(res);
	return ret;
}

/*
 * rpmb_req_read_data_ufs() of 4.14: the request, then the frames into the
 * same buffer. UFS wants the block count in the request, which the TEE
 * leaves 0 as eMMC wants it.
 */
static int ufs_mtk_rpmb_soter_read(struct ufs_hba *hba, u8 *frames,
				   u32 nframes)
{
	struct ufs_mtk_rpmb_frame *req = (void *)frames;
	const struct ufs_mtk_rpmb_xfer xfer[] = {
		{ true, frames, 1 },
		{ false, frames, nframes },
	};
	int ret;

	req->block_count = cpu_to_be16(nframes);
	ret = ufs_mtk_rpmb_verify(hba, req, RPMB_READ_DATA, 1, nframes);
	if (ret)
		return ret;

	return ufs_mtk_rpmb_cmd_seq(hba, xfer, ARRAY_SIZE(xfer));
}

/* rpmb_req_get_wc_ufs(NULL, &wc, NULL) of 4.14 */
static int ufs_mtk_rpmb_soter_get_cnt(struct ufs_hba *hba, u32 *wc)
{
	struct ufs_mtk_rpmb_xfer xfer[2];
	struct ufs_mtk_rpmb_frame *f;
	int ret;

	/* Request and response, not on the stack: they go to the device */
	f = kcalloc(2, sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	f[0].req_resp = cpu_to_be16(RPMB_GET_WRITE_COUNTER);
	get_random_bytes(f[0].nonce, sizeof(f[0].nonce));

	xfer[0] = (struct ufs_mtk_rpmb_xfer){ true, &f[0], 1 };
	xfer[1] = (struct ufs_mtk_rpmb_xfer){ false, &f[1], 1 };
	ret = ufs_mtk_rpmb_cmd_seq(hba, xfer, ARRAY_SIZE(xfer));
	if (ret)
		goto out;

	if (memcmp(f[0].nonce, f[1].nonce, sizeof(f[0].nonce))) {
		dev_err(hba->dev, "rpmb0: write counter nonce mismatch\n");
		ret = RPMB_NONCE_ERROR;
	} else if (f[1].result) {
		dev_err(hba->dev, "rpmb0: write counter result 0x%04x\n",
			be16_to_cpu(f[1].result));
		ret = RPMB_RESULT_ERROR;
	} else {
		*wc = be32_to_cpu(f[1].write_counter);
	}

out:
	kfree(f);
	return ret;
}

/* use_mitee of rpmb_init() in 4.14 */
static bool ufs_mtk_rpmb_mitee = true;

static void ufs_mtk_rpmb_detect_tee(void)
{
	const char *args, *p;

	if (!of_chosen || of_property_read_string(of_chosen, "bootargs", &args))
		return;

	p = strstr(args, "androidboot.tee_type=");
	if (p)
		ufs_mtk_rpmb_mitee = p[strlen("androidboot.tee_type=")] == '1';
}

/* rpmb_req_get_wc_ufs(NULL, NULL, frame) of 4.14: the response in place */
static int ufs_mtk_rpmb_mitee_get_cnt(struct ufs_hba *hba, u8 *frame)
{
	const struct ufs_mtk_rpmb_xfer xfer[] = {
		{ true, frame, 1 },
		{ false, frame, 1 },
	};
	int ret;

	ret = ufs_mtk_rpmb_verify(hba, (void *)frame, RPMB_GET_WRITE_COUNTER,
				  1, 1);
	if (ret)
		return ret;

	return ufs_mtk_rpmb_cmd_seq(hba, xfer, ARRAY_SIZE(xfer));
}

/* rpmb_ioctl_ufs() of 4.14, the RPMB_IOCTL_SOTER_* commands */
static long ufs_mtk_rpmb_ioctl(struct file *file, unsigned int cmd,
			       unsigned long arg)
{
	struct ufs_hba *hba = READ_ONCE(ufs_mtk_rpmb_hba);
	void __user *uarg = (void __user *)arg;
	u32 size, nframes, val;
	__le32 lsize;
	u8 *buf;
	long ret;

	switch (cmd) {
	case RPMB_IOCTL_SOTER_GET_CNT:
		if (ufs_mtk_rpmb_mitee)
			break;
		ret = ufs_mtk_rpmb_soter_get_cnt(hba, &val);
		if (!ret && copy_to_user(uarg, &val, sizeof(val)))
			ret = -EFAULT;
		return ret;
	case RPMB_IOCTL_SOTER_GET_WR_SIZE:
		val = ufs_mtk_rpmb_get_rw_size(hba);
		return copy_to_user(uarg, &val, sizeof(val)) ? -EFAULT : 0;
	case RPMB_IOCTL_SOTER_WRITE_DATA:
	case RPMB_IOCTL_SOTER_READ_DATA:
	case RPMB_IOCTL_SOTER_SET_KEY:
		break;
	default:
		dev_notice(hba->dev, "rpmb0: unsupported ioctl %u\n", cmd);
		return -ENOTTY;
	}

	/* The size, little endian, and that many bytes of frames */
	if (copy_from_user(&lsize, uarg, sizeof(lsize)))
		return -EFAULT;
	size = le32_to_cpu(lsize);
	nframes = size / RPMB_FRAME_SIZE;
	if (size > RPMB_DATA_BUFF_SIZE - sizeof(lsize) || !nframes)
		return -EINVAL;

	buf = kmalloc(sizeof(lsize) + size, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	if (copy_from_user(buf, uarg, sizeof(lsize) + size)) {
		ret = -EFAULT;
		goto out;
	}

	switch (cmd) {
	case RPMB_IOCTL_SOTER_GET_CNT:
		ret = ufs_mtk_rpmb_mitee_get_cnt(hba, buf + sizeof(lsize));
		break;
	case RPMB_IOCTL_SOTER_WRITE_DATA:
		ret = ufs_mtk_rpmb_soter_write(hba, buf + sizeof(lsize),
					       nframes, RPMB_WRITE_DATA);
		break;
	case RPMB_IOCTL_SOTER_READ_DATA:
		ret = ufs_mtk_rpmb_soter_read(hba, buf + sizeof(lsize),
					      nframes);
		break;
	default:
		/* rpmb_cmd_req() of 4.14 sends one frame for the key */
		ret = ufs_mtk_rpmb_soter_write(hba, buf + sizeof(lsize), 1,
					       RPMB_PROGRAM_KEY);
		break;
	}

	if (!ret && copy_to_user(uarg, buf, sizeof(lsize) + size))
		ret = -EFAULT;
out:
	kfree(buf);
	return ret;
}

static const struct file_operations ufs_mtk_rpmb_fops = {
	.owner		= THIS_MODULE,
	.unlocked_ioctl	= ufs_mtk_rpmb_ioctl,
};

/**
 * ufshcd_mtk_rpmb_add - add /dev/rpmb0, rpmb_init() of 4.14
 * @hba: per-adapter instance, with its RPMB W-LU added
 */
void ufshcd_mtk_rpmb_add(struct ufs_hba *hba)
{
	struct class *class;
	struct device *dev;
	dev_t devt;
	int ret;

	if (ufs_mtk_rpmb_hba)
		return;

	ret = alloc_chrdev_region(&devt, 0, 1, "rpmb");
	if (ret)
		goto err;

	ufs_mtk_rpmb_detect_tee();
	WRITE_ONCE(ufs_mtk_rpmb_hba, hba);
	cdev_init(&ufs_mtk_rpmb_cdev, &ufs_mtk_rpmb_fops);
	ret = cdev_add(&ufs_mtk_rpmb_cdev, devt, 1);
	if (ret)
		goto err_region;

	class = class_create("rpmb");
	if (IS_ERR(class)) {
		ret = PTR_ERR(class);
		goto err_cdev;
	}

	dev = device_create(class, NULL, devt, NULL, "rpmb%d", 0);
	if (IS_ERR(dev)) {
		ret = PTR_ERR(dev);
		goto err_class;
	}

	dev_info(hba->dev, "rpmb0 added\n");
	return;

err_class:
	class_destroy(class);
err_cdev:
	cdev_del(&ufs_mtk_rpmb_cdev);
err_region:
	WRITE_ONCE(ufs_mtk_rpmb_hba, NULL);
	unregister_chrdev_region(devt, 1);
err:
	dev_err(hba->dev, "%s: no rpmb0: %d\n", __func__, ret);
}
