/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __USB_MIXER_AUDIENT_H
#define __USB_MIXER_AUDIENT_H

#include "mixer.h"

#define USB_AUDIENT_VID (0x2708)
#define USB_EVO4_PID (0x0006)
#define USB_ID14_MK1_PID (0x0002)

int snd_audient_controls_create(struct usb_mixer_interface *mixer);

#endif /* __USB_MIXER_AUDIENT_H */
