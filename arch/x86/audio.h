#ifndef ARCH_X86_AUDIO_H
#define ARCH_X86_AUDIO_H

#include <synth/types.h>

bool hda_probe(int rate);
int hda_open(int rate);
int hda_space(void);
int hda_write(const int16_t *frames, int count);
void hda_close(void);
void hda_quiet(void);
const char *hda_name(void);
bool hda_record_present(bool *recording);
int hda_record_open(void);
int hda_record_read(int16_t *frames, int max);
void hda_record_close(void);

/* USB audio (64-bit kernel) */
bool usbaudio_present(void);
const char *usbaudio_name(void);
int usbaudio_open(int rate);
int usbaudio_space(void);
int usbaudio_write(const int16_t *frames, int count);
void usbaudio_close(void);
bool usbaudio_record_present(bool *recording);
int usbaudio_record_open(void);
int usbaudio_record_read(int16_t *frames, int max);
void usbaudio_record_close(void);

#endif
