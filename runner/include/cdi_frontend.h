/* SDL presentation/input shell. It consumes published MCD212 frames and feeds
 * the transport-neutral IKAT host-input mask; it never touches guest state. */
#pragma once
#include "player_config.h"

void cdi_frontend_configure(const CdiPlayerConfig *config);

int  cdi_frontend_init(int capture_mouse);
int  cdi_frontend_pump(void); /* zero after the player requests shutdown */
void cdi_frontend_shutdown(void);

/* Save the composed backbuffer as PNG (recomp-presentation-core encoder). */
int cdi_frontend_capture(const char *path);

/* Host audio delivery counters from the recomp-audio-core bridge. */
typedef struct CdiAudioDelivery {
    int open;                 /* an output device and bridge exist */
    int device_hz;
    double fill_ms;           /* queued source audio */
    double correction;        /* servo ratio correction */
    unsigned long long pushed_frames, pulled_frames;
    unsigned long long underrun_events, overflow_drops;
    unsigned long long silence_frames; /* host silence fed during guest silence */
} CdiAudioDelivery;
int cdi_frontend_audio_delivery(CdiAudioDelivery *out);
