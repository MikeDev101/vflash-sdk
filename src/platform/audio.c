#include "vflash/audio.h"
#include "vflash/mmu.h"
#include <stddef.h>

#define SOUND_BASE 0xB0000000u
#define SOUND_REG(offset) (*(volatile uint32_t *)(uintptr_t)(SOUND_BASE + (offset)))
#define VOICE_REG(v, offset) SOUND_REG(((uint32_t)(v) << 6) + (offset))

// The voices run in the mode the boot ROM streams CD audio with: 16-bit signed
// PCM, looping, one sample per 44100 Hz output frame, one voice per side. It is
// the only streaming setup known from retail software, and the only one V.Dream
// plays. Other sample rates are resampled as they are written to the ring.
#define VFLASH_AUDIO_HW_RATE      44100u
#define VFLASH_AUDIO_VOICE_MODE   0x10u
#define VFLASH_AUDIO_VOICE_STEP   0x1000u
#define VFLASH_AUDIO_VOICE_LEFT   0x00FFu
#define VFLASH_AUDIO_VOICE_RIGHT  0xFF00u
#define VFLASH_AUDIO_VOICES       0x03u

// Ring sizes and indices are in 44100 Hz samples, about 743 ms in total.
#define VFLASH_AUDIO_RING_SAMPLES 32768u
#define VFLASH_AUDIO_RING_MASK    (VFLASH_AUDIO_RING_SAMPLES - 1u)
// Silence kept after the write cursor, so underruns do not replay old audio.
#define VFLASH_AUDIO_SILENCE      512u
#define VFLASH_AUDIO_MAX_QUEUED   (VFLASH_AUDIO_RING_SAMPLES - VFLASH_AUDIO_SILENCE - 128u)

// Static DMA ring buffers in SDRAM
static int16_t s_ring_left[VFLASH_AUDIO_RING_SAMPLES] __attribute__((aligned(64)));
static int16_t s_ring_right[VFLASH_AUDIO_RING_SAMPLES] __attribute__((aligned(64)));

static bool s_active = false;
static bool s_paused = false;
static bool s_hardware_started = false;
static uint32_t s_prebuffer_threshold = 2048;
static uint8_t s_channels = 2;
static uint32_t s_start_addr = 0;
static uint32_t s_end_addr = 0;

static uint32_t s_write_idx = 0;
static uint32_t s_last_hw_idx = 0;
static uint32_t s_queued_samples = 0;

// Resampler: source frames advanced per ring sample (Q16), the position between
// the last two source frames, and the last source frame of each channel.
static uint32_t s_resample_step = 65536u;
static uint32_t s_resample_phase = 0;
static int32_t s_resample_prev[2] = { 0, 0 };

static uint64_t s_hw_samples_played = 0;
static uint32_t s_samples_written = 0;
static uint32_t s_underrun_count = 0;
static bool s_in_underrun = false;

static void clean_ring_range(uint32_t start_idx, uint32_t sample_count)
{
    if (sample_count == 0) return;
    if (sample_count >= VFLASH_AUDIO_RING_SAMPLES) {
        vflash_dcache_clean_range(s_ring_left, sizeof(s_ring_left));
        if (s_channels == 2) {
            vflash_dcache_clean_range(s_ring_right, sizeof(s_ring_right));
        }
        return;
    }
    uint32_t first = VFLASH_AUDIO_RING_SAMPLES - start_idx;
    if (first > sample_count) first = sample_count;
    vflash_dcache_clean_range(&s_ring_left[start_idx], first * sizeof(int16_t));
    if (s_channels == 2) {
        vflash_dcache_clean_range(&s_ring_right[start_idx], first * sizeof(int16_t));
    }
    uint32_t rem = sample_count - first;
    if (rem > 0) {
        vflash_dcache_clean_range(&s_ring_left[0], rem * sizeof(int16_t));
        if (s_channels == 2) {
            vflash_dcache_clean_range(&s_ring_right[0], rem * sizeof(int16_t));
        }
    }
}

static uint32_t hw_to_source_frames(uint32_t hw_samples)
{
    return (uint32_t)(((uint64_t)hw_samples * s_resample_step) >> 16);
}

static void configure_voice(uint32_t v, const int16_t *ring, uint32_t volume)
{
    uint32_t base = (uint32_t)(uintptr_t)ring;
    VOICE_REG(v, 0x00) = base + (s_last_hw_idx << 1);
    VOICE_REG(v, 0x04) = base + ((VFLASH_AUDIO_RING_SAMPLES - 1u) << 1); // Last sample, inclusive
    VOICE_REG(v, 0x08) = base; // Loop address
    VOICE_REG(v, 0x0C) = VFLASH_AUDIO_VOICE_MODE;
    VOICE_REG(v, 0x10) = VFLASH_AUDIO_VOICE_STEP;
    VOICE_REG(v, 0x14) = 0xFFFFFFFFu;
    VOICE_REG(v, 0x18) = 0xFFFF0000u;
    VOICE_REG(v, 0x1C) = 0xFFFFFFFFu;
    VOICE_REG(v, 0x20) = volume;
    VOICE_REG(v, 0x24) = 0;
}

// The threshold is in source frames; at low sample rates half a ring is enough.
static bool prebuffer_ready(void)
{
    return hw_to_source_frames(s_queued_samples) >= s_prebuffer_threshold ||
           s_queued_samples >= VFLASH_AUDIO_RING_SAMPLES / 2u;
}

// Key on both voices at the ring's read position. Mono plays the left ring on
// both sides.
static void start_hardware_voices(void)
{
    configure_voice(0, s_ring_left, VFLASH_AUDIO_VOICE_LEFT);
    configure_voice(1, (s_channels == 2) ? s_ring_right : s_ring_left,
                    VFLASH_AUDIO_VOICE_RIGHT);
    SOUND_REG(0x1010) = VFLASH_AUDIO_VOICES;
    s_hardware_started = true;
}

static void reset_hardware_voices(void)
{
    // Key-off all voices
    SOUND_REG(0x1018) = 0xFFFFFFFFu;
    SOUND_REG(0x101C) = 0xFFFFFFFFu;

    // Zero all 64 voice register blocks
    for (uint32_t v = 0; v < 64; ++v) {
        VOICE_REG(v, 0x00) = 0;
        VOICE_REG(v, 0x04) = 0;
        VOICE_REG(v, 0x08) = 0;
        VOICE_REG(v, 0x0C) = 0;
        VOICE_REG(v, 0x10) = 0;
        VOICE_REG(v, 0x14) = 0xFFFFFFFFu;
        VOICE_REG(v, 0x18) = 0xFFFFFFFFu;
        VOICE_REG(v, 0x1C) = 0xFFFFFFFFu;
        VOICE_REG(v, 0x20) = 0;
        VOICE_REG(v, 0x24) = 0;
    }

    // Set Master Volume to Maximum (left and right halves)
    SOUND_REG(0x1188) = 0x7FFF7FFFu;
    SOUND_REG(0x1184) = 0xFFFFFFFFu;
}

bool vflash_audio_init(const vflash_audio_config_t *config)
{
    vflash_audio_config_t default_cfg = {
        .sample_rate = 22050,
        .channels = 1,
        .format = VFLASH_AUDIO_FMT_S16LE,
        .buffer_samples = 4096
    };
    if (!config) config = &default_cfg;

    if (config->channels != 1 && config->channels != 2) return false;
    if (config->format != VFLASH_AUDIO_FMT_S16LE) return false;
    if (config->sample_rate < 4000 || config->sample_rate > 48000) return false;

    s_channels = config->channels;
    s_resample_step = (config->sample_rate << 16) / VFLASH_AUDIO_HW_RATE;
    s_resample_phase = 0;
    s_resample_prev[0] = 0;
    s_resample_prev[1] = 0;

    s_prebuffer_threshold = (config->buffer_samples > 0) ? config->buffer_samples : 4096u;
    if (s_prebuffer_threshold < 1024u) s_prebuffer_threshold = 1024u;
    if (s_prebuffer_threshold > 8192u) s_prebuffer_threshold = 8192u;

    // Clear static ring buffers
    for (uint32_t i = 0; i < VFLASH_AUDIO_RING_SAMPLES; ++i) {
        s_ring_left[i] = 0;
        s_ring_right[i] = 0;
    }
    clean_ring_range(0, VFLASH_AUDIO_RING_SAMPLES);

    reset_hardware_voices();

    s_start_addr = (uint32_t)(uintptr_t)s_ring_left;
    s_end_addr = s_start_addr + (VFLASH_AUDIO_RING_SAMPLES << 1);

    s_write_idx = 0;
    s_last_hw_idx = 0;
    s_queued_samples = 0;
    s_hw_samples_played = 0;
    s_samples_written = 0;
    s_underrun_count = 0;
    s_in_underrun = false;
    s_paused = false;
    s_hardware_started = false;
    s_active = true;

    return true;
}

void vflash_audio_update(void)
{
    if (!s_active || s_paused || !s_hardware_started) return;

    // Read current DMA hardware fetch address
    uint32_t hw_addr = VOICE_REG(0, 0x28);
    uint32_t hw_idx = 0;
    if (hw_addr >= s_start_addr && hw_addr < s_end_addr) {
        hw_idx = (hw_addr - s_start_addr) >> 1;
    }

    // Calculate consumed samples
    uint32_t consumed = (hw_idx >= s_last_hw_idx) ?
                        (hw_idx - s_last_hw_idx) :
                        (VFLASH_AUDIO_RING_SAMPLES - s_last_hw_idx + hw_idx);

    if (consumed > 0) {
        s_hw_samples_played += consumed;

        // Zero out consumed buffer space so underruns play silence
        uint32_t idx = s_last_hw_idx;
        while (idx != hw_idx) {
            s_ring_left[idx] = 0;
            if (s_channels == 2) {
                s_ring_right[idx] = 0;
            }
            idx = (idx + 1u) & VFLASH_AUDIO_RING_MASK;
        }
        clean_ring_range(s_last_hw_idx, consumed);
        s_last_hw_idx = hw_idx;

        if (consumed >= s_queued_samples) {
            if (!s_in_underrun && s_queued_samples > 0) {
                s_underrun_count++;
                s_in_underrun = true;
            }
            // All previously queued valid audio has now been consumed (zero valid samples
            // remain in the ring). Keep the voices running and place silence ahead of hw_idx,
            // counted in s_queued_samples so the ring invariant
            // ((s_last_hw_idx + s_queued_samples) & MASK == s_write_idx) holds strictly.
            s_write_idx = (hw_idx + VFLASH_AUDIO_SILENCE) & VFLASH_AUDIO_RING_MASK;
            s_queued_samples = VFLASH_AUDIO_SILENCE;
            for (uint32_t k = 0; k < VFLASH_AUDIO_SILENCE; ++k) {
                uint32_t z = (hw_idx + k) & VFLASH_AUDIO_RING_MASK;
                s_ring_left[z] = 0;
                if (s_channels == 2) {
                    s_ring_right[z] = 0;
                }
            }
            clean_ring_range(hw_idx, VFLASH_AUDIO_SILENCE);
        } else {
            s_queued_samples -= consumed;
        }
    }
}

// Source frames that fit in the ring after resampling.
static uint32_t available_frames(void)
{
    if (s_queued_samples >= VFLASH_AUDIO_MAX_QUEUED) return 0;
    return hw_to_source_frames(VFLASH_AUDIO_MAX_QUEUED - s_queued_samples);
}

uint32_t vflash_audio_get_queued_bytes(void)
{
    vflash_audio_update();
    return hw_to_source_frames(s_queued_samples) * (uint32_t)s_channels * sizeof(int16_t);
}

uint32_t vflash_audio_get_available_bytes(void)
{
    vflash_audio_update();
    return available_frames() * (uint32_t)s_channels * sizeof(int16_t);
}

uint32_t vflash_audio_write(const void *samples, uint32_t num_bytes)
{
    if (!s_active || !samples || num_bytes == 0) return 0;

    vflash_audio_update();

    uint32_t frame_bytes = (s_channels == 2) ? 4u : 2u;
    uint32_t requested_frames = (s_channels == 2) ? (num_bytes >> 2) : (num_bytes >> 1);
    if (requested_frames == 0) return 0;

    uint32_t avail_frames = available_frames();
    uint32_t frames_to_write = (requested_frames < avail_frames) ? requested_frames : avail_frames;
    if (frames_to_write == 0) return 0;

    const int16_t *src = (const int16_t *)samples;
    uint32_t start_w = s_write_idx;
    uint32_t w = start_w;

    for (uint32_t i = 0; i < frames_to_write; ++i) {
        int32_t left = *src++;
        int32_t right = (s_channels == 2) ? *src++ : left;
        // Linear interpolation from the previous source frame to this one
        while (s_resample_phase < 65536u) {
            int32_t t = (int32_t)(s_resample_phase >> 2);
            s_ring_left[w] = (int16_t)(s_resample_prev[0] +
                                       (((left - s_resample_prev[0]) * t) >> 14));
            if (s_channels == 2) {
                s_ring_right[w] = (int16_t)(s_resample_prev[1] +
                                            (((right - s_resample_prev[1]) * t) >> 14));
            }
            w = (w + 1u) & VFLASH_AUDIO_RING_MASK;
            s_resample_phase += s_resample_step;
        }
        s_resample_phase -= 65536u;
        s_resample_prev[0] = left;
        s_resample_prev[1] = right;
    }

    uint32_t hw_samples = (w - start_w) & VFLASH_AUDIO_RING_MASK;
    s_write_idx = w;
    s_queued_samples += hw_samples;
    s_samples_written += frames_to_write;
    s_in_underrun = false;

    // Pre-zero buffer space ahead of write cursor so underruns play silence,
    // not stale looping audio from previous passes.
    for (uint32_t k = 0; k < VFLASH_AUDIO_SILENCE; ++k) {
        uint32_t z = (w + k) & VFLASH_AUDIO_RING_MASK;
        s_ring_left[z] = 0;
        if (s_channels == 2) {
            s_ring_right[z] = 0;
        }
    }
    clean_ring_range(start_w, hw_samples + VFLASH_AUDIO_SILENCE);

    // Start hardware voice DMA once prebuffer threshold is met
    if (!s_hardware_started && !s_paused && prebuffer_ready()) {
        start_hardware_voices();
    }

    return frames_to_write * frame_bytes;
}

bool vflash_audio_write_blocking(const void *samples, uint32_t num_bytes)
{
    if (!s_active || !samples) return false;

    const uint8_t *ptr = (const uint8_t *)samples;
    uint32_t remaining = num_bytes;

    while (remaining > 0) {
        uint32_t written = vflash_audio_write(ptr, remaining);
        if (written > 0) {
            ptr += written;
            remaining -= written;
        } else {
            vflash_audio_update();
        }
    }

    return true;
}

void vflash_audio_pause(bool pause)
{
    if (!s_active || s_paused == pause) return;

    vflash_audio_update();
    s_paused = pause;
    if (s_paused) {
        // Key off hardware voices
        SOUND_REG(0x1018) = VFLASH_AUDIO_VOICES;
        s_hardware_started = false;
    } else {
        // Resume key on if prebuffered
        if (prebuffer_ready()) {
            start_hardware_voices();
        }
    }
}

void vflash_audio_get_stats(vflash_audio_stats_t *stats)
{
    if (!stats) return;
    vflash_audio_update();

    stats->samples_played = (uint32_t)((s_hw_samples_played * s_resample_step) >> 16);
    stats->samples_written = s_samples_written;
    stats->underrun_count = s_underrun_count;
    stats->current_hw_addr = VOICE_REG(0, 0x28);
    stats->queued_bytes = vflash_audio_get_queued_bytes();
    stats->available_bytes = vflash_audio_get_available_bytes();
    stats->active = s_active;
    stats->paused = s_paused;
}

void vflash_audio_shutdown(void)
{
    if (!s_active) return;
    reset_hardware_voices();
    s_active = false;
    s_paused = false;
    s_hardware_started = false;
    s_queued_samples = 0;
}
