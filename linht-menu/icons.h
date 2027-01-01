/* SPDX-License-Identifier: GPL-3.0-or-later */
/* made by dev/icons.py: the antialiased icons of the header, the alpha
 * (0 to 255) of each pixel, blended over the header in the colour of the
 * moment */
#ifndef ICONS_H
#define ICONS_H

/* the keypad lock, 7 x 10 */
#define ICON_LOCK_W 7
#define ICON_LOCK_H 10
static const unsigned char icon_lock[10][7] = {
    {   0,  21, 169, 223, 169,  21,   0 },
    {   0, 184, 138,  34, 138, 184,   0 },
    {   0, 252,   0,   0,   0, 252,   0 },
    {   0, 255,   0,   0,   0, 255,   0 },
    { 202, 255, 255, 255, 255, 255, 202 },
    { 255, 255, 255, 255, 255, 255, 255 },
    { 255, 255, 255, 255, 255, 255, 255 },
    { 255, 255, 255, 255, 255, 255, 255 },
    { 202, 255, 255, 255, 255, 255, 202 },
    {   0,   0,   0,   0,   0,   0,   0 },
};

/* GNSS, a location pin, 7 x 10 */
#define ICON_PIN_W 7
#define ICON_PIN_H 10
static const unsigned char icon_pin[10][7] = {
    {   0,  63, 188, 223, 188,  63,   0 },
    {  63, 249, 255, 255, 255, 249,  63 },
    { 188, 255, 187,  72, 187, 255, 188 },
    { 239, 255,  72,   0,  72, 255, 239 },
    { 217, 255, 187,  72, 187, 255, 217 },
    {  67, 254, 255, 255, 255, 254,  67 },
    {   0, 161, 255, 255, 255, 161,   0 },
    {   0,  21, 236, 255, 236,  21,   0 },
    {   0,   0,  96, 255,  96,   0,   0 },
    {   0,   0,   0, 128,   0,   0,   0 },
};

#endif
