/*
 * TI TAS3004 audio codec with equalizer
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_AUDIO_TAS3004_H
#define HW_AUDIO_TAS3004_H

#include "hw/i2c/i2c.h"

#define TYPE_TAS3004 "tas3004"

/* The volume of both channels as a factor in 16.16 fixed point */
void tas3004_get_gain(I2CSlave *i2c, uint32_t gain[2]);

#endif
