// SPDX-License-Identifier: GPL-2.0
/*
 * mtu3_dr.c - dual role switch and host glue layer
 *
 * Copyright (C) 2016 MediaTek Inc.
 *
 * Author: Chunfeng Yun <chunfeng.yun@mediatek.com>
 */

#include <linux/delay.h>
#include <linux/usb.h>

#include "mtu3.h"
#include "mtu3_dr.h"
#include "mtu3_debug.h"

#define USB2_PORT 2
#define USB3_PORT 3

static inline struct ssusb_mtk *otg_sx_to_ssusb(struct otg_switch_mtk *otg_sx)
{
	return container_of(otg_sx, struct ssusb_mtk, otg_switch);
}

static void toggle_opstate(struct ssusb_mtk *ssusb)
{
	mtu3_setbits(ssusb->mac_base, U3D_DEVICE_CONTROL, DC_SESSION);
	mtu3_setbits(ssusb->mac_base, U3D_POWER_MANAGEMENT, SOFT_CONN);
}

/* only port0 supports dual-role mode */
static int ssusb_port0_switch(struct ssusb_mtk *ssusb,
	int version, bool tohost)
{
	void __iomem *ibase = ssusb->ippc_base;
	u32 value;

	dev_dbg(ssusb->dev, "%s (switch u%d port0 to %s)\n", __func__,
		version, tohost ? "host" : "device");

	if (version == USB2_PORT) {
		/* 1. power off and disable u2 port0 */
		value = mtu3_readl(ibase, SSUSB_U2_CTRL(0));
		value |= SSUSB_U2_PORT_PDN | SSUSB_U2_PORT_DIS;
		mtu3_writel(ibase, SSUSB_U2_CTRL(0), value);

		/* 2. power on, enable u2 port0 and select its mode */
		value = mtu3_readl(ibase, SSUSB_U2_CTRL(0));
		value &= ~(SSUSB_U2_PORT_PDN | SSUSB_U2_PORT_DIS);
		value = tohost ? (value | SSUSB_U2_PORT_HOST_SEL) :
			(value & (~SSUSB_U2_PORT_HOST_SEL));
		mtu3_writel(ibase, SSUSB_U2_CTRL(0), value);
	} else {
		/* 1. power off and disable u3 port0 */
		value = mtu3_readl(ibase, SSUSB_U3_CTRL(0));
		value |= SSUSB_U3_PORT_PDN | SSUSB_U3_PORT_DIS;
		mtu3_writel(ibase, SSUSB_U3_CTRL(0), value);

		/* 2. power on, enable u3 port0 and select its mode */
		value = mtu3_readl(ibase, SSUSB_U3_CTRL(0));
		value &= ~(SSUSB_U3_PORT_PDN | SSUSB_U3_PORT_DIS);
		value = tohost ? (value | SSUSB_U3_PORT_HOST_SEL) :
			(value & (~SSUSB_U3_PORT_HOST_SEL));
		mtu3_writel(ibase, SSUSB_U3_CTRL(0), value);
	}

	return 0;
}

static void switch_port_to_host(struct ssusb_mtk *ssusb)
{
	u32 check_clk = 0;

	dev_dbg(ssusb->dev, "%s\n", __func__);

	ssusb_port0_switch(ssusb, USB2_PORT, true);

	if (ssusb->otg_switch.is_u3_drd) {
		ssusb_port0_switch(ssusb, USB3_PORT, true);
		check_clk = SSUSB_U3_MAC_RST_B_STS;
	}

	ssusb_check_clocks(ssusb, check_clk);

	/* after all clocks are stable */
	toggle_opstate(ssusb);
}

static void switch_port_to_device(struct ssusb_mtk *ssusb)
{
	u32 check_clk = 0;

	dev_dbg(ssusb->dev, "%s\n", __func__);

	ssusb_port0_switch(ssusb, USB2_PORT, false);

	if (ssusb->otg_switch.is_u3_drd) {
		ssusb_port0_switch(ssusb, USB3_PORT, false);
		check_clk = SSUSB_U3_MAC_RST_B_STS;
	}

	ssusb_check_clocks(ssusb, check_clk);
}

int ssusb_set_vbus(struct otg_switch_mtk *otg_sx, int is_on)
{
	struct ssusb_mtk *ssusb = otg_sx_to_ssusb(otg_sx);
	struct regulator *vbus = otg_sx->vbus;
	int ret;

	/* vbus is optional */
	if (!vbus)
		return 0;

	dev_dbg(ssusb->dev, "%s: turn %s\n", __func__, is_on ? "on" : "off");

	if (is_on) {
		ret = regulator_enable(vbus);
		if (ret) {
			dev_err(ssusb->dev, "vbus regulator enable failed\n");
			return ret;
		}
	} else {
		regulator_disable(vbus);
	}

	return 0;
}

static void ssusb_dev_role_apply(struct ssusb_mtk *ssusb, bool on);

/* a device below a root hub of the xHCI this controller populated */
static int ssusb_host_dev_match(struct usb_device *udev, void *data)
{
	struct ssusb_mtk *ssusb = data;

	return udev->parent && udev->bus->controller->parent == ssusb->dev;
}

/*
 * The port may only be taken from the xHCI once the USB core has removed
 * the devices that were on it: while it still stops their endpoints the
 * xHCI needs the port, and without it the command never completes ("HC
 * died", no later plug gets a host). The 4.14 driver (mtu3_dr_v2.c) and
 * MediaTek's 6.12 mtu3 wait 50 ms and then unregister the xHCI, which waits
 * for the rest; this driver keeps the xHCI, so wait for the devices, up to
 * 3 s for a storage device, then the same 50 ms for their slots.
 */
static void ssusb_host_wait_idle(struct ssusb_mtk *ssusb)
{
	int i;

	if (!usb_for_each_dev(ssusb, ssusb_host_dev_match))
		return;

	for (i = 0; i < 300; i++) {
		msleep(10);
		if (!usb_for_each_dev(ssusb, ssusb_host_dev_match))
			break;
	}
	if (i == 300)
		dev_warn(ssusb->dev, "host devices not removed, taking the port\n");

	msleep(50);
}

/*
 * dr_mode = "otg" with a device default (role-switch-default-mode =
 * "peripheral") and a role switch provider (extcon-mtk-usb): NONE means the
 * cable went away. The port has no VBUS input (mediatek,force-vbus), so the
 * device has to be stopped then, as dr_mode = "peripheral" does, not kept
 * running as the default role, which kept D+ up and system suspend refused.
 * A host session ends with the port back on the device side, stopped.
 */
static void ssusb_mode_sw_work_dev_default(struct otg_switch_mtk *otg_sx,
					   enum usb_role desired_role)
{
	struct ssusb_mtk *ssusb = otg_sx_to_ssusb(otg_sx);

	if (desired_role == USB_ROLE_HOST) {
		if (ssusb->is_host)
			return;
		/* stop the device first, with the disconnect it never saw */
		ssusb_dev_role_apply(ssusb, false);
		pm_runtime_get_sync(ssusb->dev);
		ssusb_set_force_mode(ssusb, MTU3_DR_FORCE_HOST);
		switch_port_to_host(ssusb);
		ssusb_set_vbus(otg_sx, 1);
		ssusb->is_host = true;
		pm_runtime_put(ssusb->dev);
		return;
	}

	if (ssusb->is_host) {
		/*
		 * Only an unplug takes the devices away by itself. A data role
		 * swap keeps the partner attached until the port goes over: a
		 * phone asking to be the host gave up waiting ("Couldn't switch").
		 */
		if (desired_role == USB_ROLE_NONE)
			ssusb_host_wait_idle(ssusb);
		pm_runtime_get_sync(ssusb->dev);
		ssusb_set_force_mode(ssusb, MTU3_DR_FORCE_DEVICE);
		ssusb->is_host = false;
		ssusb_set_vbus(otg_sx, 0);
		switch_port_to_device(ssusb);
		pm_runtime_put(ssusb->dev);
	}
	ssusb_dev_role_apply(ssusb, desired_role == USB_ROLE_DEVICE);
}

static void ssusb_mode_sw_work(struct work_struct *work)
{
	struct otg_switch_mtk *otg_sx =
		container_of(work, struct otg_switch_mtk, dr_work);
	struct ssusb_mtk *ssusb = otg_sx_to_ssusb(otg_sx);
	struct mtu3 *mtu = ssusb->u3d;
	enum usb_role desired_role = otg_sx->desired_role;
	enum usb_role current_role;

	if (otg_sx->default_role == USB_ROLE_DEVICE) {
		ssusb_mode_sw_work_dev_default(otg_sx, desired_role);
		return;
	}

	current_role = ssusb->is_host ? USB_ROLE_HOST : USB_ROLE_DEVICE;

	if (desired_role == USB_ROLE_NONE) {
		/* the default mode is host as probe does */
		desired_role = USB_ROLE_HOST;
		if (otg_sx->default_role == USB_ROLE_DEVICE)
			desired_role = USB_ROLE_DEVICE;
	}

	if (current_role == desired_role)
		return;

	dev_dbg(ssusb->dev, "set role : %s\n", usb_role_string(desired_role));
	mtu3_dbg_trace(ssusb->dev, "set role : %s", usb_role_string(desired_role));
	pm_runtime_get_sync(ssusb->dev);

	switch (desired_role) {
	case USB_ROLE_HOST:
		ssusb_set_force_mode(ssusb, MTU3_DR_FORCE_HOST);
		mtu3_stop(mtu);
		switch_port_to_host(ssusb);
		ssusb_set_vbus(otg_sx, 1);
		ssusb->is_host = true;
		break;
	case USB_ROLE_DEVICE:
		ssusb_set_force_mode(ssusb, MTU3_DR_FORCE_DEVICE);
		ssusb->is_host = false;
		ssusb_set_vbus(otg_sx, 0);
		switch_port_to_device(ssusb);
		mtu3_start(mtu);
		break;
	case USB_ROLE_NONE:
	default:
		dev_err(ssusb->dev, "invalid role\n");
	}
	pm_runtime_put(ssusb->dev);
}

static void ssusb_set_mode(struct otg_switch_mtk *otg_sx, enum usb_role role)
{
	struct ssusb_mtk *ssusb = otg_sx_to_ssusb(otg_sx);

	if (ssusb->dr_mode != USB_DR_MODE_OTG)
		return;

	otg_sx->desired_role = role;
	queue_work(system_freezable_wq, &otg_sx->dr_work);
}

static int ssusb_id_notifier(struct notifier_block *nb,
	unsigned long event, void *ptr)
{
	struct otg_switch_mtk *otg_sx =
		container_of(nb, struct otg_switch_mtk, id_nb);

	ssusb_set_mode(otg_sx, event ? USB_ROLE_HOST : USB_ROLE_DEVICE);

	return NOTIFY_DONE;
}

static int ssusb_extcon_register(struct otg_switch_mtk *otg_sx)
{
	struct ssusb_mtk *ssusb = otg_sx_to_ssusb(otg_sx);
	struct extcon_dev *edev = otg_sx->edev;
	int ret;

	/* extcon is optional */
	if (!edev)
		return 0;

	otg_sx->id_nb.notifier_call = ssusb_id_notifier;
	ret = devm_extcon_register_notifier(ssusb->dev, edev, EXTCON_USB_HOST,
					&otg_sx->id_nb);
	if (ret < 0) {
		dev_err(ssusb->dev, "failed to register notifier for USB-HOST\n");
		return ret;
	}

	ret = extcon_get_state(edev, EXTCON_USB_HOST);
	dev_dbg(ssusb->dev, "EXTCON_USB_HOST: %d\n", ret);

	/* default as host, switch to device mode if needed */
	if (!ret)
		ssusb_set_mode(otg_sx, USB_ROLE_DEVICE);

	return 0;
}

/*
 * We provide an interface via debugfs to switch between host and device modes
 * depending on user input.
 * This is useful in special cases, such as uses TYPE-A receptacle but also
 * wants to support dual-role mode.
 */
void ssusb_mode_switch(struct ssusb_mtk *ssusb, int to_host)
{
	struct otg_switch_mtk *otg_sx = &ssusb->otg_switch;

	ssusb_set_mode(otg_sx, to_host ? USB_ROLE_HOST : USB_ROLE_DEVICE);
}

void ssusb_set_force_mode(struct ssusb_mtk *ssusb,
			  enum mtu3_dr_force_mode mode)
{
	u32 value;

	value = mtu3_readl(ssusb->ippc_base, SSUSB_U2_CTRL(0));
	switch (mode) {
	case MTU3_DR_FORCE_DEVICE:
		value |= SSUSB_U2_PORT_FORCE_IDDIG | SSUSB_U2_PORT_RG_IDDIG;
		break;
	case MTU3_DR_FORCE_HOST:
		value |= SSUSB_U2_PORT_FORCE_IDDIG;
		value &= ~SSUSB_U2_PORT_RG_IDDIG;
		break;
	case MTU3_DR_FORCE_NONE:
		value &= ~(SSUSB_U2_PORT_FORCE_IDDIG | SSUSB_U2_PORT_RG_IDDIG);
		break;
	default:
		return;
	}
	mtu3_writel(ssusb->ippc_base, SSUSB_U2_CTRL(0), value);
}

static int ssusb_role_sw_set(struct usb_role_switch *sw, enum usb_role role)
{
	struct ssusb_mtk *ssusb = usb_role_switch_get_drvdata(sw);
	struct otg_switch_mtk *otg_sx = &ssusb->otg_switch;

	ssusb_set_mode(otg_sx, role);

	return 0;
}

static enum usb_role ssusb_role_sw_get(struct usb_role_switch *sw)
{
	struct ssusb_mtk *ssusb = usb_role_switch_get_drvdata(sw);

	return ssusb->is_host ? USB_ROLE_HOST : USB_ROLE_DEVICE;
}

static int ssusb_role_sw_register(struct otg_switch_mtk *otg_sx)
{
	struct usb_role_switch_desc role_sx_desc = { 0 };
	struct ssusb_mtk *ssusb = otg_sx_to_ssusb(otg_sx);
	struct device *dev = ssusb->dev;
	enum usb_dr_mode mode;

	if (!otg_sx->role_sw_used)
		return 0;

	mode = usb_get_role_switch_default_mode(dev);
	if (mode == USB_DR_MODE_PERIPHERAL)
		otg_sx->default_role = USB_ROLE_DEVICE;
	else
		otg_sx->default_role = USB_ROLE_HOST;

	role_sx_desc.set = ssusb_role_sw_set;
	role_sx_desc.get = ssusb_role_sw_get;
	role_sx_desc.fwnode = dev_fwnode(dev);
	role_sx_desc.driver_data = ssusb;
	role_sx_desc.allow_userspace_control = true;
	otg_sx->role_sw = usb_role_switch_register(dev, &role_sx_desc);
	if (IS_ERR(otg_sx->role_sw))
		return PTR_ERR(otg_sx->role_sw);

	/*
	 * With a device default the port has no VBUS input (see
	 * ssusb_mode_sw_work_dev_default()), so only the role switch provider
	 * knows about a cable: it sets the device role on a plug, including
	 * one present at boot (extcon-mtk-usb does at ~3 s), and none on an
	 * unplug. Start with no role. Started in the default device role, a
	 * phone booted without a cable had the device running with D+ up as
	 * soon as the gadget bound, and every system suspend was refused.
	 */
	ssusb_set_mode(otg_sx, otg_sx->default_role == USB_ROLE_DEVICE ?
		       USB_ROLE_NONE : otg_sx->default_role);

	return 0;
}

int ssusb_otg_switch_init(struct ssusb_mtk *ssusb)
{
	struct otg_switch_mtk *otg_sx = &ssusb->otg_switch;
	int ret = 0;

	INIT_WORK(&otg_sx->dr_work, ssusb_mode_sw_work);

	if (otg_sx->manual_drd_enabled)
		ssusb_dr_debugfs_init(ssusb);
	else if (otg_sx->role_sw_used)
		ret = ssusb_role_sw_register(otg_sx);
	else
		ret = ssusb_extcon_register(otg_sx);

	return ret;
}

void ssusb_otg_switch_exit(struct ssusb_mtk *ssusb)
{
	struct otg_switch_mtk *otg_sx = &ssusb->otg_switch;

	disable_work_sync(&otg_sx->dr_work);
	usb_role_switch_unregister(otg_sx->role_sw);
}

/*
 * dr_mode = "peripheral" with a role switch provider (extcon-mtk-usb on
 * MediaTek phones). The port has no VBUS input (mediatek,force-vbus), so the
 * controller never sees the host go away: D+ stays pulled up and the gadget
 * stays configured after the cable is pulled. The 4.14 kernel stopped the
 * device for DUAL_PROP_NONE (mtu3_dr_v2.c) and MediaTek's 6.12 mtu3 does the
 * same for USB_ROLE_NONE. Only device and none are honoured here, a host role
 * needs dr_mode = "otg".
 */
static void ssusb_dev_role_apply(struct ssusb_mtk *ssusb, bool on)
{
	struct mtu3 *mtu = ssusb->u3d;
	unsigned long flags;

	pm_runtime_get_sync(ssusb->dev);
	/* keep the handler out while the lock is dropped for the callback */
	disable_irq(mtu->irq);
	spin_lock_irqsave(&mtu->lock, flags);

	/*
	 * The link interrupt never sees the cable go away (force-vbus), so
	 * mtu->connected is only cleared by the stop below. When that stop is
	 * skipped because the gadget is unbound or already stopped (adbd
	 * reopened its FunctionFS just before the cable was pulled and the
	 * UDC was unbound), the stale flag made ssusb_gadget_suspend() return
	 * -EBUSY and blocked system suspend until the next plug. The gadget
	 * driver got its disconnect when it was unbound or stopped, so only
	 * drop the flag and the runtime PM reference the link took.
	 */
	if (!on && mtu->connected && (!mtu->gadget_driver || !mtu->is_active)) {
		mtu->connected = 0;
		mtu->g.speed = USB_SPEED_UNKNOWN;
		pm_runtime_put(mtu->dev);
	}

	/*
	 * Without a bound gadget mtu3_gadget_start() starts the device. A
	 * running device is stopped even without one: in otg mode
	 * mtu3_gadget_stop() leaves the device running (the role switch owns
	 * it there). When the UDC was unbound as the cable went away, the
	 * device stayed on, the gadget bound again pulled D+ up, and with the
	 * forced VBUS the IP never went to sleep: "ip sleep failed", -EBUSY,
	 * every system suspend refused until the next plug.
	 */
	if (on == mtu->is_active || (on && !mtu->gadget_driver))
		goto out;

	dev_info(ssusb->dev, "device role: %s\n", on ? "start" : "stop");
	if (on) {
		mtu3_start(mtu);
	} else {
		/*
		 * Report the disconnect the link interrupt never saw while the
		 * device is still powered, so that the endpoint queues the gadget
		 * driver disables really stop. Disabled after mtu3_stop() powered
		 * the device down, a queue stayed active and the next session got
		 * no OUT data ("Rx 1 Active Now!", adb offline).
		 */
		if (mtu->connected) {
			mtu->connected = 0;
			mtu->g.speed = USB_SPEED_UNKNOWN;
			mtu3_gadget_disconnect(mtu);
			pm_runtime_put(mtu->dev);
		}
		mtu3_stop(mtu);
	}
out:
	spin_unlock_irqrestore(&mtu->lock, flags);
	enable_irq(mtu->irq);
	pm_runtime_put(ssusb->dev);
}

static void ssusb_dev_role_sw_work(struct work_struct *work)
{
	struct otg_switch_mtk *otg_sx =
		container_of(work, struct otg_switch_mtk, dr_work);

	ssusb_dev_role_apply(otg_sx_to_ssusb(otg_sx),
			     otg_sx->desired_role == USB_ROLE_DEVICE);
}

static int ssusb_dev_role_sw_set(struct usb_role_switch *sw,
				 enum usb_role role)
{
	struct ssusb_mtk *ssusb = usb_role_switch_get_drvdata(sw);
	struct otg_switch_mtk *otg_sx = &ssusb->otg_switch;

	otg_sx->desired_role = role;
	queue_work(system_freezable_wq, &otg_sx->dr_work);

	return 0;
}

static enum usb_role ssusb_dev_role_sw_get(struct usb_role_switch *sw)
{
	struct ssusb_mtk *ssusb = usb_role_switch_get_drvdata(sw);

	return ssusb->u3d->is_active ? USB_ROLE_DEVICE : USB_ROLE_NONE;
}

int ssusb_dev_role_sw_init(struct ssusb_mtk *ssusb)
{
	struct otg_switch_mtk *otg_sx = &ssusb->otg_switch;
	struct usb_role_switch_desc role_sx_desc = { 0 };
	struct usb_role_switch *sw;

	/* get_ssusb_rscs() reads usb-role-switch for dual-role mode only */
	if (!of_property_read_bool(ssusb->dev->of_node, "usb-role-switch"))
		return 0;

	INIT_WORK(&otg_sx->dr_work, ssusb_dev_role_sw_work);
	/* until the provider says otherwise, start at bind as before */
	otg_sx->desired_role = USB_ROLE_DEVICE;

	role_sx_desc.set = ssusb_dev_role_sw_set;
	role_sx_desc.get = ssusb_dev_role_sw_get;
	role_sx_desc.fwnode = dev_fwnode(ssusb->dev);
	role_sx_desc.driver_data = ssusb;
	role_sx_desc.allow_userspace_control = true;
	sw = usb_role_switch_register(ssusb->dev, &role_sx_desc);
	if (IS_ERR(sw)) {
		/* the port keeps working, only without unplug detection */
		dev_err(ssusb->dev, "device role switch: %ld\n", PTR_ERR(sw));
		return PTR_ERR(sw);
	}
	otg_sx->role_sw = sw;

	return 0;
}

void ssusb_dev_role_sw_exit(struct ssusb_mtk *ssusb)
{
	struct otg_switch_mtk *otg_sx = &ssusb->otg_switch;

	if (!otg_sx->role_sw)
		return;

	usb_role_switch_unregister(otg_sx->role_sw);
	cancel_work_sync(&otg_sx->dr_work);
	otg_sx->role_sw = NULL;
}
