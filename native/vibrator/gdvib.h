/* Vibration requests to GuestDroid on the host: lines "vibrate MS" (0: off) on /dev/gdinput. */
#ifndef GDVIB_H
#define GDVIB_H
void gdvib_send(unsigned int ms);
#endif
