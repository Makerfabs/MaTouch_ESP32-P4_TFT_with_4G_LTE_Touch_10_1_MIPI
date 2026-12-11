#include "update_mode.h"
/* Shared caller compatibility; offline firmware never enters update/provision mode. */
void update_mode_request(bool add) { (void)add; }
bool update_mode_pending(void) { return false; }
void update_mode_run(uint16_t *fb, int way) { (void)fb; (void)way; }
void update_mode_hold_way(int q) { (void)q; }
void provision_mode_request(void) { }
bool provision_mode_wanted(void) { return false; }
void provision_mode_keep_usb(void) { }
void provision_mode_run(uint16_t *fb) { (void)fb; }
