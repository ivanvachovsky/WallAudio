/* Zumungo shim: the AirPlay core sets volume here; the box's own volume (host callback) takes it. */
#pragma once
void dac_set_volume(float volume_db);
