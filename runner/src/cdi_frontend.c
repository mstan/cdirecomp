#define SDL_MAIN_HANDLED
#include <SDL.h>

#include "cdi_frontend.h"
#include "debug_server.h"
#include "cdi_runtime.h"
#include "cdi_input.h"
#include "recomp_input.h"
#include "cdi_media.h"
#include "cdi_audio.h"
#include "mcd212_video.h"
#include "cdi_render_profile.h"
#include "cdi_raster_jobs.h"
#include "cdi_gpu.h"
#include "cdi_presentation.h"

#include <recomp_audio.h>
#include <retro_presentation/png.h>
#include <retro_presentation/sdl2.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef CDI_GPU_HLE
#define CDI_GPU_HLE 0
#endif

/* Host delivery: presentation geometry, the upload texture and PNG capture come
 * from recomp-presentation-core; audio clock bridging/resampling comes from
 * recomp-audio-core. MCD212 rendering and ADPCM synthesis stay in the engine. */
#define CDI_DISPLAY_WIDTH 768   /* 4:3 display box used when not fitting the window */
#define CDI_DISPLAY_HEIGHT 576

typedef struct {
    SDL_Window *window;
    SDL_Renderer *renderer;
    RpSdl2 *presentation;   /* owns the streaming upload texture */
    SDL_Texture *texture;   /* borrowed from presentation */
    SDL_Texture *native_target;
    SDL_Texture *gpu_presented;
    SDL_GameController *controller;
    SDL_JoystickID controller_id;
    SDL_AudioDeviceID audio_device;
    recomp_audio *audio_bridge;
    int audio_rate;
    uint64_t audio_source_mark;   /* bridge pulled_frames at the last guest PCM */
    uint64_t audio_silence_frames;
    uint32_t *pixels;
    uint16_t texture_width, texture_height;
    uint64_t shown_generation;
    uint64_t shown_content;
    uint64_t shown_epoch;
    uint64_t next_event_ms;
    int fullscreen;
    int mouse_captured;
    int host_cursor_hidden;   /* hidden because the CD-i pointer is on screen */
    int capture_mouse;
    float mouse_x_fraction, mouse_y_fraction;
    unsigned scale;
    int redraw;
} Frontend;

#ifndef CDI_PRODUCT_NAME
#define CDI_PRODUCT_NAME "Philips CD-i"
#endif

static Frontend s;
static CdiPlayerConfig options;
static int options_ready;
static const char *capture_path;
static int capture_result;
static int capture_backbuffer(const char *path);
void cdi_frontend_configure(const CdiPlayerConfig *config) {
    options = *config;
    options_ready = 1;
}

static void close_controller(void) {
    if (s.controller) SDL_GameControllerClose(s.controller);
    s.controller = NULL;
    s.controller_id = -1;
}

static void open_first_controller(void) {
    if(s.controller || options.input_source!=2)return;
    int selected=-1,candidates=0,exact=0;
    for(int i=0;i<SDL_NumJoysticks();i++) {
        if(!SDL_IsGameController(i))continue;
        char guid[40];
        SDL_JoystickGetGUIDString(SDL_JoystickGetDeviceGUID(i),guid,sizeof guid);
        if(options.gamepad_guid[0] && strcmp(guid,options.gamepad_guid))continue;
        if(options.gamepad_instance && (uint32_t)SDL_JoystickGetDeviceInstanceID(i)+1u==options.gamepad_instance) {
            selected=i;exact=1;break;
        }
        selected=i;candidates++;
    }
    if(selected<0 || (!exact && candidates!=1))return;
    s.controller=SDL_GameControllerOpen(selected);
    if(s.controller)s.controller_id=SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(s.controller));
}

static void set_fullscreen(int enabled) {
    Uint32 flags = enabled ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0;
    if (SDL_SetWindowFullscreen(s.window, flags) == 0) s.fullscreen = enabled;
}

static int apply_mouse_capture(void) {
    int wanted = s.capture_mouse && cdi_input_mouse_active();
    if (wanted == s.mouse_captured) return 1;
    if (wanted) {
        if (SDL_SetRelativeMouseMode(SDL_TRUE) != 0) {
            fprintf(stderr, "[frontend] cannot capture relative mouse: %s\n",
                    SDL_GetError());
            return 0;
        }
        SDL_SetWindowGrab(s.window, SDL_TRUE);
        SDL_ShowCursor(SDL_DISABLE);
    } else {
        SDL_SetWindowGrab(s.window, SDL_FALSE);
        SDL_SetRelativeMouseMode(SDL_FALSE);
        SDL_ShowCursor(SDL_ENABLE);
    }
    s.host_cursor_hidden = 0;
    s.mouse_captured = wanted;
    return 1;
}

/* While the absolute-mouse CD-i pointer is drawn, the host cursor would be a
 * second pointer over the same picture: hide it. It returns as soon as the
 * guest disables its cursor, the mouse stops driving the CD-i (focus loss or
 * mouse input off) or the frontend shuts down. Relative capture owns the
 * cursor itself (apply_mouse_capture), so this path leaves it alone. */
static void sync_host_cursor(void) {
    Mcd212VideoCursorState cursor;
    int hide = 0;
    if (s.mouse_captured) { s.host_cursor_hidden = 0; return; }
    if (s.window && cdi_input_mouse_active()) {
        mcd212_video_debug_cursor(&cursor);
        hide = cursor.enabled != 0;
    }
    if (hide == s.host_cursor_hidden) return;
    SDL_ShowCursor(hide ? SDL_DISABLE : SDL_ENABLE);
    s.host_cursor_hidden = hide;
}

static void restore_host_cursor(void) {
    if (s.host_cursor_hidden && !s.mouse_captured) SDL_ShowCursor(SDL_ENABLE);
    s.host_cursor_hidden = 0;
}

static uint32_t input_mask(void) {
    const Uint8 *key = SDL_GetKeyboardState(NULL);
    uint32_t mask = 0;
    if (options.input_source == 1) {
        const int defaults[6]={80,82,79,81,29,27};
        const int extras[6]={SDL_SCANCODE_A,SDL_SCANCODE_W,SDL_SCANCODE_D,SDL_SCANCODE_S,SDL_SCANCODE_RETURN,SDL_SCANCODE_BACKSPACE};
        for (int i=0;i<6;i++) {
            int code=options.key_bind[i];
            if ((code>0 && code<SDL_NUM_SCANCODES && key[code]) ||
                (code==defaults[i] && (key[extras[i]] || (i==4 && key[SDL_SCANCODE_SPACE])))) mask |= 1u<<i;
        }
    }
    if (s.controller && options.input_source == 2) {
        ri_device device={0};
        for(int button=0;button<SDL_CONTROLLER_BUTTON_MAX && button<32;button++)
            if(SDL_GameControllerGetButton(s.controller,(SDL_GameControllerButton)button))device.buttons|=1u<<button;
        for(int axis=0;axis<SDL_CONTROLLER_AXIS_MAX && axis<RI_MAX_AXES;axis++)
            device.axes[axis]=SDL_GameControllerGetAxis(s.controller,(SDL_GameControllerAxis)axis);
        for(int i=0;i<6;i++)if(ri_binding_held(&device,(uint32_t)options.pad_bind[i],16000))mask|=1u<<i;
    }
    return mask;
}

/* Destination of the game image in drawable pixels. Fit to screen fills the
 * whole drawable; otherwise the core's aspect fit keeps the 4:3 display box. */
static CdiPresentationLayout output_layout(void) {
    CdiPresentationLayout layout = {0, 0, 0, 0, 0};
    int width, height;
    if (!s.renderer || SDL_GetRendererOutputSize(s.renderer, &width, &height) != 0 ||
        width <= 0 || height <= 0) return layout;
    if (options.fit_to_screen) {
        layout.width = width;
        layout.height = height;
        return layout;
    }
    return cdi_presentation_fit(width, height, CDI_DISPLAY_WIDTH, CDI_DISPLAY_HEIGHT);
}

static void mouse_motion(int x, int y, int dx, int dy) {
    if (!cdi_input_mouse_active()) return;
    Mcd212VideoCursorState cursor;
    mcd212_video_debug_cursor(&cursor);
    if (!s.capture_mouse && cursor.enabled && s.texture_width && s.texture_height) {
        int window_width, window_height, drawable_width, drawable_height, pending_x, pending_y;
        float logical_x, logical_y;
        /* Window points -> drawable pixels (HiDPI) -> the presented frame. */
        SDL_GetWindowSize(s.window, &window_width, &window_height);
        if (window_width <= 0 || window_height <= 0 ||
            SDL_GetRendererOutputSize(s.renderer, &drawable_width, &drawable_height) != 0) return;
        CdiPresentationLayout layout = output_layout();
        if (!cdi_presentation_point_to_logical(&layout, s.texture_width, s.texture_height,
                (float)x * (float)drawable_width / (float)window_width,
                (float)y * (float)drawable_height / (float)window_height,
                &logical_x, &logical_y)) return;
        int target_x = (int)logical_x;
        int target_y = (int)logical_y;
        if (options.mouse_invert_x) target_x = s.texture_width - 1 - target_x;
        if (options.mouse_invert_y) target_y = s.texture_height - 1 - target_y;
        cdi_input_pending_relative(&pending_x, &pending_y);
        cdi_input_mouse_motion(target_x - cursor.x - pending_x,
                               target_y - cursor.y - pending_y);
    } else {
        float scale = options.mouse_sensitivity / 0.06f;
        s.mouse_x_fraction += dx * scale * (options.mouse_invert_x ? -1.f : 1.f);
        s.mouse_y_fraction += dy * scale * (options.mouse_invert_y ? -1.f : 1.f);
        dx = (int)s.mouse_x_fraction; dy = (int)s.mouse_y_fraction;
        s.mouse_x_fraction -= dx; s.mouse_y_fraction -= dy;
        cdi_input_mouse_motion(dx, dy);
    }
}

static void release_texture(void) {
    rp_sdl2_destroy(s.presentation);
    s.presentation = NULL;
    s.texture = NULL;
}

static int ensure_texture(uint16_t width, uint16_t height) {
    if (s.texture && width == s.texture_width && height == s.texture_height) return 1;
    if (s.native_target){SDL_DestroyTexture(s.native_target);s.native_target=NULL;}
    /* The presentation core owns the streaming upload texture (blend none,
     * nearest/linear per the player option). */
    if (!s.presentation)
        s.presentation = rp_sdl2_create(s.renderer, SDL_PIXELFORMAT_ARGB8888,
                                        width, height, options.linear_filter ? 1 : 0);
    else if (!rp_sdl2_resize(s.presentation, width, height))
        release_texture();
    s.texture = rp_sdl2_texture(s.presentation);
    if (!s.texture) {
        fprintf(stderr, "[frontend] cannot create %ux%u texture: %s\n",
                width, height, SDL_GetError());
        release_texture();
        return 0;
    }
    s.texture_width = width;
    s.texture_height = height;
    if(cdi_render_profile_init(s.renderer,s.texture)) {
        /* An actual native-size offscreen draw keeps hardware qualification
         * meaningful even for hidden windows. Both measured backends use this
         * same presentation boundary; no enhanced-size host buffer exists. */
        s.native_target=SDL_CreateTexture(s.renderer,SDL_PIXELFORMAT_ARGB8888,
            SDL_TEXTUREACCESS_TARGET,width,height);
        if(!s.native_target)return 0;
        SDL_SetTextureBlendMode(s.native_target,SDL_BLENDMODE_NONE);
    }
#if CDI_GPU_HLE
    cdi_gpu_init(s.renderer,s.texture);
#endif
    return 1;
}

static int present_frame(void) {
    uint16_t width, height;
    uint64_t generation, content;
#if CDI_GPU_HLE
    if(s.shown_epoch!=cdi_raster_epoch()) {
        s.redraw=1;s.shown_content=0;s.gpu_presented=NULL;s.shown_epoch=cdi_raster_epoch();
    }
#endif
    uint32_t count = mcd212_video_copy_changed_frame(NULL,
        MCD212_VIDEO_MAX_WIDTH * MCD212_VIDEO_MAX_HEIGHT, s.shown_content,
        &width, &height, &generation, &content);
    if (!generation || (generation == s.shown_generation && !s.redraw)) return 1;
    if(!ensure_texture(width,height))return 0;
    cdi_render_profile_frame();
    SDL_Texture *presented=NULL;
    int portable_dirty=count || s.redraw;
#if CDI_GPU_HLE
    const CdiRasterFrame *frame=cdi_raster_acquire();
    if(frame && frame->generation==generation && frame->width==width && frame->height==height) {
        if(count || s.redraw || !s.gpu_presented || cdi_render_profile_wants_readback(generation)) {
            const uint32_t *check=NULL;
            if(cdi_render_profile_wants_readback(generation)) {
                mcd212_video_copy_frame(s.pixels,MCD212_VIDEO_MAX_WIDTH*MCD212_VIDEO_MAX_HEIGHT,NULL,NULL,NULL);check=s.pixels;
            }
            s.gpu_presented=cdi_gpu_render(frame,s.scale,check);
            if(!s.gpu_presented)portable_dirty=1;
        }
        presented=s.gpu_presented;
        if(!presented && portable_dirty) {
            if(!cdi_raster_native(frame,s.pixels,MCD212_VIDEO_MAX_WIDTH*MCD212_VIDEO_MAX_HEIGHT)){cdi_raster_release(frame);return 0;}
        }
    } else if(portable_dirty) {
        mcd212_video_copy_frame(s.pixels,MCD212_VIDEO_MAX_WIDTH*MCD212_VIDEO_MAX_HEIGHT,NULL,NULL,NULL);
    }
    cdi_raster_release(frame);
    if(!presented)cdi_gpu_native_fallback(width,height,s.scale);
#else
    if(portable_dirty)mcd212_video_copy_frame(s.pixels,MCD212_VIDEO_MAX_WIDTH*MCD212_VIDEO_MAX_HEIGHT,NULL,NULL,NULL);
#endif
    if (!presented && portable_dirty) {
        cdi_render_profile_begin(0);
        if (!rp_sdl2_upload(s.presentation, s.pixels, (int)width * 4)) {
            fprintf(stderr, "[frontend] texture update failed: %s\n", SDL_GetError());
            return 0;
        }
        if(cdi_render_profile_enabled())SDL_RenderFlush(s.renderer);
        cdi_render_profile_end(0);
        cdi_render_profile_upload((uint64_t)width*height*4);
    }
    s.shown_content = content;
    /* Keep field cadence and resize/expose redraws even when the existing
     * texture is unchanged. Only copying/uploading that texture is elided. */
    if(!presented)presented=s.texture;
    if(presented==s.texture && s.native_target) {
        if(SDL_SetRenderTarget(s.renderer,s.native_target))return 0;
        cdi_render_profile_begin(1);
        SDL_SetRenderDrawColor(s.renderer,0,0,0,255);SDL_RenderClear(s.renderer);
        SDL_RenderCopy(s.renderer,s.texture,NULL,NULL);SDL_RenderFlush(s.renderer);
        cdi_render_profile_end(1);
        cdi_render_profile_readback(s.renderer,s.pixels,width,height,generation);
        if(SDL_SetRenderTarget(s.renderer,NULL))return 0;
        presented=s.native_target;
    }
    cdi_render_profile_begin(2);
    SDL_SetRenderDrawColor(s.renderer, 0, 0, 0, 255);
    SDL_RenderClear(s.renderer);
    CdiPresentationLayout layout = output_layout();
    SDL_Rect destination = {layout.x, layout.y, layout.width, layout.height};
    if (layout.width > 0 && layout.height > 0)
        rp_sdl2_copy(s.presentation, presented, NULL, &destination, width, height, 0);
    if(cdi_render_profile_enabled())SDL_RenderFlush(s.renderer);
    cdi_render_profile_end(2);
    if(capture_path){capture_result=capture_backbuffer(capture_path);capture_path=NULL;}
#if CDIRECOMP_DEVELOPMENT
    debug_cost_present_begin();
#endif
    SDL_RenderPresent(s.renderer);
#if CDIRECOMP_DEVELOPMENT
    debug_cost_present_end();
#endif
    cdi_render_profile_finish();
    s.shown_generation = generation;
    s.redraw=0;
    return 1;
}

/* CD-i audio is event driven: CIAP buffers and TACS-routed disc sectors arrive
 * as whole decoded blocks (53-213 ms at 37.8 kHz), with true silence between
 * sounds. The engine's decoded-PCM ring absorbs those blocks; the frontend
 * meters it into the recomp-audio-core bridge so the bridge holds a steady
 * cushion, while the bridge resamples to the device rate and servos clock
 * drift. Gaps are silence, never a loop of the previous sound. */
#define CDI_AUDIO_TARGET_MS 50.0    /* bridge cushion (the core default) */
#define CDI_AUDIO_RING_MS 400.0     /* bridge capacity, incl. backlog release */
#define CDI_AUDIO_LOW_MS 10.0       /* silence floor when the guest has nothing queued */
#define CDI_AUDIO_IDLE_MS 250.0     /* > largest decoded block: the guest is silent */
#define CDI_AUDIO_BACKLOG_MS 300.0  /* engine ring beyond this reaches the servo */

static void SDLCALL audio_pull(void *user, Uint8 *stream, int bytes) {
    (void)user;
    recomp_audio_pull(s.audio_bridge, (int16_t *)stream,
                      bytes / (int)(sizeof(int16_t) * CDI_AUDIO_OUTPUT_CHANNELS));
}

static void open_audio(void) {
    SDL_AudioSpec desired, obtained;
    rab_config config;
    SDL_zero(desired);
    desired.freq = CDI_AUDIO_OUTPUT_RATE;
    desired.format = AUDIO_S16SYS;
    desired.channels = CDI_AUDIO_OUTPUT_CHANNELS;
    desired.samples = 1024;
    desired.callback = audio_pull;
    /* The device keeps its native rate; the shared bridge resamples to it. */
    s.audio_device = SDL_OpenAudioDevice(NULL, 0, &desired, &obtained,
                                         SDL_AUDIO_ALLOW_FREQUENCY_CHANGE);
    if (!s.audio_device) {
        fprintf(stderr, "[frontend] audio output unavailable: %s\n", SDL_GetError());
        return;
    }
    rab_config_defaults(&config);
    config.delivery_profile = RECOMP_AUDIO_GENESIS;
    config.channels = CDI_AUDIO_OUTPUT_CHANNELS;
    config.source_rate = CDI_AUDIO_OUTPUT_RATE;
    config.host_rate = obtained.freq;
    config.target_ms = CDI_AUDIO_TARGET_MS;
    config.ring_ms = CDI_AUDIO_RING_MS;
    config.stretch_enable = 0;
    s.audio_bridge = recomp_audio_create(&config);
    if (!s.audio_bridge) {
        fprintf(stderr, "[frontend] shared audio bridge refused the %d Hz output device\n",
                obtained.freq);
        SDL_CloseAudioDevice(s.audio_device);
        s.audio_device = 0;
        return;
    }
    s.audio_rate = obtained.freq;
    s.audio_source_mark = 0;
    s.audio_silence_frames = 0;
    SDL_PauseAudioDevice(s.audio_device, 0);
}

static void close_audio(void) {
    CdiAudioDelivery d;
    /* One bounded summary per session: host delivery evidence in every profile. */
    if (cdi_frontend_audio_delivery(&d))
        fprintf(stderr, "[audio] recomp-audio-core %d Hz: guest %llu frames, silence %llu, "
                "device pulled %llu, underruns %llu, overflow drops %llu\n",
                d.device_hz, d.pushed_frames - d.silence_frames, d.silence_frames,
                d.pulled_frames, d.underrun_events, d.overflow_drops);
    /* Stop the callback before releasing the bridge it reads. */
    if (s.audio_device) SDL_CloseAudioDevice(s.audio_device);
    recomp_audio_destroy(s.audio_bridge);
    s.audio_device = 0;
    s.audio_bridge = NULL;
}

static void push_silence(uint32_t frames) {
    static const int16_t zero[512 * CDI_AUDIO_OUTPUT_CHANNELS];
    s.audio_silence_frames += frames;
    while (frames) {
        int n = frames > 512u ? 512 : (int)frames;
        recomp_audio_push(s.audio_bridge, zero, n);
        frames -= (uint32_t)n;
    }
}

static uint32_t ms_frames(double ms) {
    return ms > 0.0 ? (uint32_t)(ms * CDI_AUDIO_OUTPUT_RATE / 1000.0) : 0u;
}

/* Move up to `wanted` decoded guest frames into the bridge. */
static uint32_t push_guest(uint32_t wanted, int volume) {
    int16_t pcm[2048 * CDI_AUDIO_OUTPUT_CHANNELS];
    uint32_t moved = 0, frames;
    while (moved < wanted &&
           (frames = cdi_audio_read_frames(pcm, wanted - moved < 2048u ? wanted - moved : 2048u)) != 0) {
        if(volume!=100)for(uint32_t i=0;i<frames*CDI_AUDIO_OUTPUT_CHANNELS;i++)
            pcm[i]=(int16_t)((int32_t)pcm[i]*volume/100);
        recomp_audio_push(s.audio_bridge, pcm, (int)frames);
        moved += frames;
    }
    return moved;
}

static void pump_audio(void) {
    CdiAudioState guest;
    rab_stats stats;
    if (!s.audio_device) return;
    int volume=options.enable_audio ? options.volume : 0;
    SDL_LockAudioDevice(s.audio_device);
    uint32_t moved = push_guest(ms_frames(CDI_AUDIO_TARGET_MS - recomp_audio_fill_ms(s.audio_bridge)), volume);
    /* A guest clock running ahead of the device grows the engine ring; hand
     * the excess to the bridge so its servo can correct the drift. */
    cdi_audio_debug_state(&guest);
    uint32_t backlog_limit = ms_frames(CDI_AUDIO_BACKLOG_MS);
    if (guest.queued_frames > backlog_limit)
        moved += push_guest(guest.queued_frames - backlog_limit, volume);
    recomp_audio_stats(s.audio_bridge, &stats);
    if (moved || guest.queued_frames) {
        s.audio_source_mark = stats.pulled_frames;
    } else {
        double fill = recomp_audio_fill_ms(s.audio_bridge);
        double idle_ms = (double)(stats.pulled_frames - s.audio_source_mark) * 1000.0 /
                         (double)s.audio_rate;
        double floor_ms = idle_ms > CDI_AUDIO_IDLE_MS ? CDI_AUDIO_TARGET_MS : CDI_AUDIO_LOW_MS;
        if (fill < floor_ms) push_silence(ms_frames(floor_ms - fill));
    }
    SDL_UnlockAudioDevice(s.audio_device);
}

int cdi_frontend_audio_delivery(CdiAudioDelivery *out) {
    rab_stats stats;
    if (!out) return 0;
    memset(out, 0, sizeof *out);
    if (!s.audio_device) return 0;
    SDL_LockAudioDevice(s.audio_device);
    recomp_audio_stats(s.audio_bridge, &stats);
    out->fill_ms = recomp_audio_fill_ms(s.audio_bridge);
    out->silence_frames = s.audio_silence_frames;
    SDL_UnlockAudioDevice(s.audio_device);
    out->open = 1;
    out->device_hz = s.audio_rate;
    out->correction = stats.last_correction;
    out->pushed_frames = stats.pushed_frames;
    out->pulled_frames = stats.pulled_frames;
    out->underrun_events = stats.underrun_events;
    out->overflow_drops = stats.overflow_drops;
    return 1;
}

int cdi_frontend_init(int capture_mouse) {
    if(!options_ready)cdi_player_config_defaults(&options);
    SDL_SetMainReady();
    SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, options.linear_filter ? "linear" : "nearest");
#if CDI_GPU_HLE
    if(!getenv("SDL_RENDER_DRIVER"))SDL_SetHint(SDL_HINT_RENDER_DRIVER,"opengl");
#endif
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS) != 0) {
        fprintf(stderr, "[frontend] SDL initialization failed: %s\n", SDL_GetError());
        return 0;
    }
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) == 0) {
        open_audio();
    } else {
        fprintf(stderr, "[frontend] audio subsystem unavailable: %s\n",
                SDL_GetError());
    }
    s.window = SDL_CreateWindow(CDI_PRODUCT_NAME,
                                SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                options.window_width, options.window_width * (options.fit_to_screen ? 9 : 12) / 16, SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI |
                                (getenv("CDI_WINDOW_HIDDEN")?SDL_WINDOW_HIDDEN:0));
    if (!s.window) {
        fprintf(stderr, "[frontend] window creation failed: %s\n", SDL_GetError());
        cdi_frontend_shutdown();
        return 0;
    }
    s.renderer = SDL_CreateRenderer(s.window, -1, SDL_RENDERER_ACCELERATED);
    if (!s.renderer)
        s.renderer = SDL_CreateRenderer(s.window, -1, SDL_RENDERER_SOFTWARE);
    if (!s.renderer) {
        fprintf(stderr, "[frontend] renderer creation failed: %s\n", SDL_GetError());
        cdi_frontend_shutdown();
        return 0;
    }
    s.pixels = (uint32_t *)malloc((size_t)MCD212_VIDEO_MAX_WIDTH *
                                  MCD212_VIDEO_MAX_HEIGHT * sizeof(uint32_t));
    if (!s.pixels) {
        fprintf(stderr, "[frontend] framebuffer allocation failed\n");
        cdi_frontend_shutdown();
        return 0;
    }
    s.controller_id = -1;
    if(options.fullscreen)set_fullscreen(1);
    s.scale=1;
    if(getenv("CDI_INTERNAL_SCALE")) {
        unsigned value=(unsigned)strtoul(getenv("CDI_INTERNAL_SCALE"),NULL,10);
        if(value && value<=64 && !(value&(value-1u)))s.scale=value;
    }
    s.redraw=1;
#if CDI_GPU_HLE
    mcd212_video_capture_raster(1);
#endif
    SDL_EventState(SDL_DROPFILE, SDL_ENABLE);
    open_first_controller();
    s.capture_mouse = capture_mouse;
    cdi_input_mouse_configure(options.enable_mouse && options.input_source==1);
    cdi_input_mouse_focus(
        (SDL_GetWindowFlags(s.window) & SDL_WINDOW_INPUT_FOCUS) != 0);
    if (!apply_mouse_capture()) {
        cdi_frontend_shutdown();
        return 0;
    }
    s.next_event_ms = SDL_GetTicks64();
    return 1;
}

int cdi_frontend_pump(void) {
    uint64_t now = SDL_GetTicks64();
    if (now >= s.next_event_ms) {
        SDL_Event event;
        s.next_event_ms = now + 4;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_QUIT) return 0;
            /* SDL stays initialized across the launcher handoff. Its destroyed
             * window must not change this player's focus or controls. */
            Uint32 window_id = SDL_GetWindowID(s.window);
            if ((event.type == SDL_WINDOWEVENT && event.window.windowID != window_id) ||
                (event.type == SDL_MOUSEMOTION && event.motion.windowID != window_id) ||
                ((event.type == SDL_MOUSEBUTTONDOWN || event.type == SDL_MOUSEBUTTONUP) &&
                    event.button.windowID != window_id) ||
                ((event.type == SDL_KEYDOWN || event.type == SDL_KEYUP) &&
                    event.key.windowID != window_id)) continue;
            if(event.type==SDL_RENDER_DEVICE_RESET || event.type==SDL_RENDER_TARGETS_RESET) {
                if(event.type==SDL_RENDER_DEVICE_RESET)cdi_render_profile_context_lost();
                cdi_gpu_reset(event.type==SDL_RENDER_DEVICE_RESET);s.gpu_presented=NULL;s.redraw=1;s.shown_content=0;
                release_texture();
            }
            if(event.type==SDL_WINDOWEVENT && (event.window.event==SDL_WINDOWEVENT_EXPOSED || event.window.event==SDL_WINDOWEVENT_SIZE_CHANGED || event.window.event==SDL_WINDOWEVENT_RESTORED))s.redraw=1;
            if (event.type == SDL_WINDOWEVENT &&
                (event.window.event == SDL_WINDOWEVENT_FOCUS_GAINED ||
                 event.window.event == SDL_WINDOWEVENT_FOCUS_LOST)) {
                cdi_input_mouse_focus(
                    event.window.event == SDL_WINDOWEVENT_FOCUS_GAINED);
                if (!apply_mouse_capture()) return 0;
            } else if (event.type == SDL_MOUSEMOTION) {
                mouse_motion(event.motion.x, event.motion.y, event.motion.xrel, event.motion.yrel);
            } else if (event.type == SDL_MOUSEBUTTONDOWN ||
                       event.type == SDL_MOUSEBUTTONUP) {
                int button=event.button.button==SDL_BUTTON_LEFT ? 0 :
                           event.button.button==SDL_BUTTON_RIGHT ? 1 :
                           event.button.button==SDL_BUTTON_MIDDLE ? 2 : -1;
                if(button>=0 && options.mouse_bind[button]>=0 && options.mouse_bind[button]<6) {
                    uint32_t mask=1u<<options.mouse_bind[button];
                    if(event.type==SDL_MOUSEBUTTONDOWN) mouse_motion(event.button.x,event.button.y,0,0);
                    cdi_input_mouse_button_mask(mask,event.type==SDL_MOUSEBUTTONDOWN);
                }
            } else if (event.type == SDL_KEYDOWN && !event.key.repeat) {
                if (event.key.keysym.scancode == SDL_SCANCODE_ESCAPE) return 0;
                if(event.key.keysym.scancode==SDL_SCANCODE_F8) {
                    s.scale=s.scale==64?1:s.scale*2;s.redraw=1;
                    fprintf(stderr,"[frontend] internal density %ux (F8 cycles1/2/4/8/16/32/64)\n",s.scale);
                }
                if (event.key.keysym.scancode == SDL_SCANCODE_F11 ||
                    (event.key.keysym.scancode == SDL_SCANCODE_RETURN &&
                     (event.key.keysym.mod & KMOD_ALT)))
                    set_fullscreen(!s.fullscreen);
            } else if (event.type == SDL_CONTROLLERDEVICEADDED) {
                open_first_controller();
            } else if (event.type == SDL_CONTROLLERDEVICEREMOVED &&
                       event.cdevice.which == s.controller_id) {
                close_controller();
                open_first_controller();
            } else if (event.type == SDL_DROPFILE) {
                if (cdi_media_mount(event.drop.file))
                    SDL_SetWindowTitle(s.window, CDI_PRODUCT_NAME);
                SDL_free(event.drop.file);
            }
        }
        cdi_input_set_frontend(input_mask());
        sync_host_cursor();
    }
    pump_audio();
    return present_frame();
}

void cdi_frontend_shutdown(void) {
    cdi_gpu_reset(0);
    mcd212_video_capture_raster(0);
    cdi_render_profile_shutdown();
    if(s.native_target)SDL_DestroyTexture(s.native_target);
    cdi_input_set_frontend(0);
    restore_host_cursor();
    cdi_input_mouse_focus(0);
    apply_mouse_capture();
    cdi_input_mouse_configure(0);
    close_controller();
    close_audio();
    free(s.pixels);
    release_texture();
    if (s.renderer) SDL_DestroyRenderer(s.renderer);
    if (s.window) SDL_DestroyWindow(s.window);
    SDL_Quit();
    s = (Frontend){0};
}

/* The composed backbuffer, read before the swap and encoded by the
 * presentation core's PNG writer. */
static int capture_backbuffer(const char *path) {
    if(!s.renderer || !path || !*path)return 0;
    int w,h;if(SDL_GetRendererOutputSize(s.renderer,&w,&h)!=0 || w<=0 || h<=0)return 0;
    uint32_t *pixels=(uint32_t *)malloc((size_t)w*(size_t)h*sizeof *pixels);
    if(!pixels)return 0;
    int ok=SDL_RenderReadPixels(s.renderer,NULL,SDL_PIXELFORMAT_ARGB8888,pixels,w*(int)sizeof *pixels)==0 &&
           rp_png_write_argb(path,pixels,w,h,w)==0;
    free(pixels);return ok;
}
int cdi_frontend_capture(const char *path) {
    if(!s.renderer || !path || !*path)return 0;
    capture_path=path;capture_result=0;s.redraw=1;
    if(!present_frame()){capture_path=NULL;return 0;}
    return capture_result;
}
