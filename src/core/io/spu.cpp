/*
    Copyright 2019-2026 Hydr8gon
    Copyright 2026 michyprima

    This file is part of Maelle.

    Maelle is free software: you can redistribute it and/or modify it
    under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    Maelle is distributed in the hope that it will be useful, but
    WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
    General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with Maelle. If not, see <https://www.gnu.org/licenses/>.
*/

#include <algorithm>
#include <chrono>
#include <cstring>

#include "../core.h"
#include "../emu_profile.h"
#ifdef AUDIO_CAPTURE
#include "../../ui/console/frame_log.h"
#endif

const int Spu::indexTable[] = {
    -1, -1, -1, -1, 2, 4, 6, 8
};

const int16_t Spu::adpcmTable[] = {
    0x0007, 0x0008, 0x0009, 0x000A, 0x000B, 0x000C, 0x000D, 0x000E, 0x0010, 0x0011, 0x0013, 0x0015,
    0x0017, 0x0019, 0x001C, 0x001F, 0x0022, 0x0025, 0x0029, 0x002D, 0x0032, 0x0037, 0x003C, 0x0042,
    0x0049, 0x0050, 0x0058, 0x0061, 0x006B, 0x0076, 0x0082, 0x008F, 0x009D, 0x00AD, 0x00BE, 0x00D1,
    0x00E6, 0x00FD, 0x0117, 0x0133, 0x0151, 0x0173, 0x0198, 0x01C1, 0x01EE, 0x0220, 0x0256, 0x0292,
    0x02D4, 0x031C, 0x036C, 0x03C3, 0x0424, 0x048E, 0x0502, 0x0583, 0x0610, 0x06AB, 0x0756, 0x0812,
    0x08E0, 0x09C3, 0x0ABD, 0x0BD0, 0x0CFF, 0x0E4C, 0x0FBA, 0x114C, 0x1307, 0x14EE, 0x1706, 0x1954,
    0x1BDC, 0x1EA5, 0x21B6, 0x2515, 0x28CA, 0x2CDF, 0x315B, 0x364B, 0x3BB9, 0x41B2, 0x4844, 0x4F7E,
    0x5771, 0x602F, 0x69CE, 0x7462, 0x7FFF
};

int32_t Spu::adpcmDiffs[89][16];
uint8_t Spu::adpcmNext[89][8];

Spu::Spu(Core *core): core(core) {
    // Mark the buffer as not ready
    ready.store(false);

    // Work out what each 4-bit ADPCM value does at each step index, the same for every core
    for (int index = 0; index < 89; index++) {
        for (int data = 0; data < 16; data++) {
            // Calculate the sample difference, which is subtracted unless the sign bit is set
            int32_t step = adpcmTable[index];
            int32_t diff = (step >> 3) + ((data & 1) ? (step >> 2) : 0) + ((data & 2) ? (step >> 1) : 0) +
                ((data & 4) ? step : 0);
            adpcmDiffs[index][data] = (data & 8) ? diff : -diff;
        }
        for (int data = 0; data < 8; data++)
            adpcmNext[index][data] = std::max(0, std::min(88, index + indexTable[data]));
    }
}

Spu::~Spu() {
    // Free the buffers
    delete[] bufferIn;
    delete[] bufferOut;
}

void Spu::saveState(FILE *file) {
    // Write state data to the file
    fwrite(&batchEnd, sizeof(batchEnd), 1, file);
    fwrite(&batchDone, sizeof(batchDone), 1, file);
    fwrite(&gbaFrameSequencer, sizeof(gbaFrameSequencer), 1, file);
    fwrite(gbaSoundTimers, 4, sizeof(gbaSoundTimers) / 4, file);
    fwrite(gbaEnvelopes, 1, sizeof(gbaEnvelopes), file);
    fwrite(gbaEnvTimers, 1, sizeof(gbaEnvTimers), file);
    fwrite(&gbaSweepTimer, sizeof(gbaSweepTimer), 1, file);
    fwrite(&gbaWaveDigit, sizeof(gbaWaveDigit), 1, file);
    fwrite(&gbaNoiseValue, sizeof(gbaNoiseValue), 1, file);
    fwrite(gbaWaveRam, 1, sizeof(gbaWaveRam), file);
    fwrite(&gbaSampleA, sizeof(gbaSampleA), 1, file);
    fwrite(&gbaSampleB, sizeof(gbaSampleB), 1, file);
    fwrite(&enabled, sizeof(enabled), 1, file);
    fwrite(adpcmValue, 4, sizeof(adpcmValue) / 4, file);
    fwrite(adpcmLoopValue, 4, sizeof(adpcmLoopValue) / 4, file);
    fwrite(adpcmIndex, 1, sizeof(adpcmIndex), file);
    fwrite(adpcmLoopIndex, 1, sizeof(adpcmLoopIndex), file);
    fwrite(adpcmToggle, sizeof(bool), sizeof(adpcmToggle) / sizeof(bool), file);
    fwrite(dutyCycles, 1, sizeof(dutyCycles), file);
    fwrite(noiseValues, 2, sizeof(noiseValues) / 2, file);
    fwrite(soundCurrent, 4, sizeof(soundCurrent) / 4, file);
    fwrite(soundTimers, 2, sizeof(soundTimers) / 2, file);
    fwrite(sndCapCurrent, 4, sizeof(sndCapCurrent) / 4, file);
    fwrite(sndCapTimers, 2, sizeof(sndCapTimers) / 2, file);
    fwrite(gbaSoundCntL, 1, sizeof(gbaSoundCntL), file);
    fwrite(gbaSoundCntH, 2, sizeof(gbaSoundCntH) / 2, file);
    fwrite(gbaSoundCntX, 2, sizeof(gbaSoundCntX) / 2, file);
    fwrite(&gbaMainSoundCntL, sizeof(gbaMainSoundCntL), 1, file);
    fwrite(&gbaMainSoundCntH, sizeof(gbaMainSoundCntH), 1, file);
    fwrite(&gbaMainSoundCntX, sizeof(gbaMainSoundCntX), 1, file);
    fwrite(&gbaSoundBias, sizeof(gbaSoundBias), 1, file);
    fwrite(soundCnt, 4, sizeof(soundCnt) / 4, file);
    fwrite(soundSad, 4, sizeof(soundSad) / 4, file);
    fwrite(soundTmr, 2, sizeof(soundTmr) / 2, file);
    fwrite(soundPnt, 2, sizeof(soundPnt) / 2, file);
    fwrite(soundLen, 4, sizeof(soundLen) / 4, file);
    fwrite(&mainSoundCnt, sizeof(mainSoundCnt), 1, file);
    fwrite(&soundBias, sizeof(soundBias), 1, file);
    fwrite(sndCapCnt, 1, sizeof(sndCapCnt), file);
    fwrite(sndCapDad, 4, sizeof(sndCapDad) / 4, file);
    fwrite(sndCapLen, 2, sizeof(sndCapLen) / 2, file);
    SaveStates::writeFifo(gbaFifos[0], file);
    SaveStates::writeFifo(gbaFifos[1], file);
}

void Spu::loadState(FILE *file, uint32_t) {
    // Read state data from the file, reading channel data from memory until the next batch fetches ahead
    memset(fetchCount, 0, sizeof(fetchCount));
    fread(&batchEnd, sizeof(batchEnd), 1, file);
    fread(&batchDone, sizeof(batchDone), 1, file);
    fread(&gbaFrameSequencer, sizeof(gbaFrameSequencer), 1, file);
    fread(gbaSoundTimers, 4, sizeof(gbaSoundTimers) / 4, file);
    fread(gbaEnvelopes, 1, sizeof(gbaEnvelopes), file);
    fread(gbaEnvTimers, 1, sizeof(gbaEnvTimers), file);
    fread(&gbaSweepTimer, sizeof(gbaSweepTimer), 1, file);
    fread(&gbaWaveDigit, sizeof(gbaWaveDigit), 1, file);
    fread(&gbaNoiseValue, sizeof(gbaNoiseValue), 1, file);
    fread(gbaWaveRam, 1, sizeof(gbaWaveRam), file);
    fread(&gbaSampleA, sizeof(gbaSampleA), 1, file);
    fread(&gbaSampleB, sizeof(gbaSampleB), 1, file);
    fread(&enabled, sizeof(enabled), 1, file);
    fread(adpcmValue, 4, sizeof(adpcmValue) / 4, file);
    fread(adpcmLoopValue, 4, sizeof(adpcmLoopValue) / 4, file);
    fread(adpcmIndex, 1, sizeof(adpcmIndex), file);
    fread(adpcmLoopIndex, 1, sizeof(adpcmLoopIndex), file);
    fread(adpcmToggle, sizeof(bool), sizeof(adpcmToggle) / sizeof(bool), file);
    fread(dutyCycles, 1, sizeof(dutyCycles), file);
    fread(noiseValues, 2, sizeof(noiseValues) / 2, file);
    fread(soundCurrent, 4, sizeof(soundCurrent) / 4, file);
    fread(soundTimers, 2, sizeof(soundTimers) / 2, file);
    fread(sndCapCurrent, 4, sizeof(sndCapCurrent) / 4, file);
    fread(sndCapTimers, 2, sizeof(sndCapTimers) / 2, file);
    fread(gbaSoundCntL, 1, sizeof(gbaSoundCntL), file);
    fread(gbaSoundCntH, 2, sizeof(gbaSoundCntH) / 2, file);
    fread(gbaSoundCntX, 2, sizeof(gbaSoundCntX) / 2, file);
    fread(&gbaMainSoundCntL, sizeof(gbaMainSoundCntL), 1, file);
    fread(&gbaMainSoundCntH, sizeof(gbaMainSoundCntH), 1, file);
    fread(&gbaMainSoundCntX, sizeof(gbaMainSoundCntX), 1, file);
    fread(&gbaSoundBias, sizeof(gbaSoundBias), 1, file);
    fread(soundCnt, 4, sizeof(soundCnt) / 4, file);
    fread(soundSad, 4, sizeof(soundSad) / 4, file);
    fread(soundTmr, 2, sizeof(soundTmr) / 2, file);
    fread(soundPnt, 2, sizeof(soundPnt) / 2, file);
    fread(soundLen, 4, sizeof(soundLen) / 4, file);
    fread(&mainSoundCnt, sizeof(mainSoundCnt), 1, file);
    fread(&soundBias, sizeof(soundBias), 1, file);
    fread(sndCapCnt, 1, sizeof(sndCapCnt), file);
    fread(sndCapDad, 4, sizeof(sndCapDad) / 4, file);
    fread(sndCapLen, 2, sizeof(sndCapLen) / 2, file);
    SaveStates::readFifo(gbaFifos[0], file);
    SaveStates::readFifo(gbaFifos[1], file);
    watchCapture();
}

void Spu::primeRing() {
    // Called before resuming the core. Let the audio thread discard the previous samples.
    ringStart.store(ringHead.load());
    ringCatchingUp = false;
    ringPriming.store(true);
}

void Spu::readRing(uint32_t *out, int count) {
    // Start playback with a reserve instead of running the emulator ahead of the display to fill it.
    if (ringPriming.load()) {
        uint32_t start = ringStart.load();
        ringTail.store(start, std::memory_order_release);
        ringPosition = 0;
        ringLast = 0;
        uint32_t level = ringHead.load(std::memory_order_acquire) - start;
        if (level < RING_TARGET) {
#ifdef FRAME_LOG
            ringFill = level;
#endif
            std::fill_n(out, count, 0u);
            return;
        }
        ringPriming.store(false);
    }

    // Read samples from the ring buffer, interpolating between them, a little faster when it has more than about 62 ms
    // of samples and a little slower when it has less, by up to half a percent, which can't be heard
    uint32_t tail = ringTail.load(std::memory_order_relaxed), head = ringHead.load(std::memory_order_acquire);
    float target = RING_TARGET, fill = float(head - tail) - ringPosition;
#ifdef FRAME_LOG
    ringFill = head - tail;
#endif
    if (fill > target * 4) {
        // Drop samples that piled up, like after fast-forwarding
        tail = head - uint32_t(target);
        ringPosition = 0;
        fill = target;
    }
    float ratio = 1.0f + std::max(-1.0f, std::min(1.0f, (fill - target) / target)) * 0.005f;
    for (int i = 0; i < count; i++) {
        // Repeat the last sample if the ring runs dry, without moving on
        uint32_t index = uint32_t(ringPosition);
        if (head - tail < index + 2) {
            out[i] = ringLast;
#ifdef FRAME_LOG
            ringDry = ringDry + 1;
#endif
            continue;
        }
        uint32_t a = ring[(tail + index) % RING_SIZE], b = ring[(tail + index + 1) % RING_SIZE];
        float fraction = ringPosition - index;
        int16_t low = int16_t(a) + int16_t((int16_t(b) - int16_t(a)) * fraction);
        int16_t high = int16_t(a >> 16) + int16_t((int16_t(b >> 16) - int16_t(a >> 16)) * fraction);
        out[i] = ringLast = (uint32_t(uint16_t(high)) << 16) | uint16_t(low);
        ringPosition += ratio;
    }
    uint32_t advance = uint32_t(ringPosition);
    ringPosition -= advance;
    ringTail.store(tail + advance, std::memory_order_release);
}

bool Spu::ringLow() {
    if (ringPriming.load()) return false;

    // Check if the ring needs filling faster than the display allows, starting when it's clearly low so that normal
    // wobble doesn't trigger it, and stopping when it's back at its target
    uint32_t fill = ringHead.load(std::memory_order_relaxed) - ringTail.load(std::memory_order_acquire);
    if (fill < RING_TARGET * 3 / 4) ringCatchingUp = true;
    else if (fill >= RING_TARGET) ringCatchingUp = false;
    return ringCatchingUp;
}

uint32_t *Spu::getSamples(int count) {
    // When syncing to the display, read from the ring buffer without waiting
    if (Settings::syncToDisplay && Settings::fpsLimiter) {
        uint32_t *out = new uint32_t[count];
        readRing(out, count);
        return out;
    }

    // Initialize the buffers
    if (bufferSize != uint32_t(count)) {
        delete[] bufferIn;
        delete[] bufferOut;
        bufferIn = new uint32_t[count];
        bufferOut = new uint32_t[count];
        bufferSize = count;
        bufferPointer = 0;
    }

    bool wait;

    // If FPS limit is enabled, try to wait until the buffer is filled
    // If the emulation isn't full speed, waiting would starve the audio buffer
    // So if it's taking too long, just let it play an empty buffer
    if (Settings::fpsLimiter == 2) { // Accurate
        std::chrono::steady_clock::time_point waitTime = std::chrono::steady_clock::now();
        wait = false;

        // Use a while loop to constantly check if the wait condition has been satisfied
        // This is wasteful, but ensures a swift break from the wait state
        while (!ready.load()) {
            if (std::chrono::steady_clock::now() - waitTime > std::chrono::microseconds(1000000 / 60)) {
                wait = true;
                break;
            }
        }
    }
    else { // Disabled/Light
        // Use a condition variable to save CPU cycles
        // This might take longer than expected due to the OS scheduler and other factors
        std::unique_lock<std::mutex> lock(mutex2);
        wait = !cond2.wait_for(lock, std::chrono::microseconds(1000000 / 60), [&]{ return ready.load(); });
    }

    uint32_t *out = new uint32_t[count];
    
    if (wait) {
        // Fill the output buffer with the last played sample to prevent crackles when running slow
        for (int i = 0; i < count; i++)
            out[i] = bufferOut[count - 1];
    }
    else {
        // Fill the output buffer with new data
        memcpy(out, bufferOut, count * sizeof(uint32_t));
    }

    { // Signal that the buffer was played
        std::lock_guard<std::mutex> guard(mutex1);
        ready.store(false);
        cond1.notify_one();
    }

    return out;
}

void Spu::runGbaSample() {
    // Push a dummy sample if disabled and schedule the next one
    core->schedule(GBA_SPU_SAMPLE, 512);
    if (!Settings::emulateAudio) return pushSample(0, 0);

    // Generate an audio sample
    int32_t sampleLeft = 0, sampleRight = 0;
    if (gbaMainSoundCntX & BIT(7)) {
        // Run the tone channels
        int32_t data[4] = {};
        for (int i = 0; i < 2; i++) {
            if (!(gbaMainSoundCntX & BIT(i)))
                continue;

            // Run the frequency sweeper at 128Hz when enabled (first channel only)
            if (i == 0 && gbaFrameSequencer % 256 == 128 && (gbaSoundCntL[i] & 0x70) && --gbaSweepTimer <= 0) {
                // Calculate the frequency change
                uint16_t frequency = (gbaSoundCntX[i] & 0x07FF);
                int sweep = frequency >> (gbaSoundCntL[i] & 0x07);
                if (gbaSoundCntL[i] & BIT(3)) sweep = -sweep;

                // Sweep the frequency
                frequency += sweep;

                if (frequency < 0x800) {
                    // Set the new frequency and reload the sweep timer
                    gbaSoundCntX[i] = (gbaSoundCntX[i] & ~0x07FF) | frequency;
                    gbaSweepTimer = (gbaSoundCntL[i] & 0x70) >> 4;
                }
                else {
                    // Disable the channel if the frequency is too high
                    gbaMainSoundCntX &= ~BIT(i);
                    continue;
                }
            }

            // Decrement and reload the sound timer
            gbaSoundTimers[i] -= 4;
            while ((gbaSoundTimers[i]) <= 0)
                gbaSoundTimers[i] += 2048 - (gbaSoundCntX[i] & 0x07FF);

            // Determine the point in the duty cycle where the sample switches from low to high
            int duty;
            switch ((gbaSoundCntH[i] & 0x00C0) >> 6) {
                case 0: duty = (2048 - (gbaSoundCntX[i] & 0x07FF)) * 7 / 8; break;
                case 1: duty = (2048 - (gbaSoundCntX[i] & 0x07FF)) * 6 / 8; break;
                case 2: duty = (2048 - (gbaSoundCntX[i] & 0x07FF)) * 4 / 8; break;
                case 3: duty = (2048 - (gbaSoundCntX[i] & 0x07FF)) * 2 / 8; break;
            }

            // Set the sample to low or high based on the position in the duty cycle
            data[i] = (gbaSoundTimers[i] < duty) ? -0x80 : 0x80;

            // Run the length counter at 256Hz when enabled
            // A length of n plays for (64 - n) / 256 seconds (GBATEK), so the count goes up and the channel stops
            // when it wraps to zero, which leaves a full length for a restart without a new one
            if (gbaFrameSequencer % 128 == 0 && (gbaSoundCntX[i] & BIT(14))) {
                gbaSoundCntH[i] = (gbaSoundCntH[i] & ~0x003F) | ((gbaSoundCntH[i] + 1) & 0x003F);
                if ((gbaSoundCntH[i] & 0x003F) == 0)
                    gbaMainSoundCntX &= ~BIT(i);
            }

            // Run the envelope timer at 64Hz
            if (gbaFrameSequencer == 448 && --gbaEnvTimers[i] <= 0) {
                if (gbaEnvTimers[i] == 0) {
                    // Adjust the envelope volume if the timer period was non-zero
                    if ((gbaSoundCntH[i] & BIT(11)) && gbaEnvelopes[i] < 15)
                        gbaEnvelopes[i]++;
                    else if (!(gbaSoundCntH[i] & BIT(11)) && gbaEnvelopes[i] > 0)
                        gbaEnvelopes[i]--;
                }
                else {
                    // The envelope seems to reset with a period of zero?
                    gbaEnvelopes[i] = (gbaSoundCntH[i] & 0xF000) >> 12;
                }

                // Reload the envelope timer
                gbaEnvTimers[i] = (gbaSoundCntH[i] & 0x0700) >> 8;
            }

            // Apply the envelope volume
            data[i] = data[i] * gbaEnvelopes[i] / 15;
        }

        // Run the wave channel
        if ((gbaMainSoundCntX & BIT(2)) && (gbaSoundCntL[1] & BIT(7))) {
            // Decrement and reload the sound timer
            // Each reload increases the current wave digit
            gbaSoundTimers[2] -= 64;
            while ((gbaSoundTimers[2]) <= 0) {
                gbaSoundTimers[2] += (2048 - (gbaSoundCntX[2] & 0x07FF));
                gbaWaveDigit = (gbaWaveDigit + 1) % 64;
            }

            // Determine which wave RAM bank to read from
            // If the dimension is set to 2, samples from the other bank will play after the first 32 samples
            int bank = (gbaSoundCntL[1] & BIT(6)) >> 6;
            if ((gbaSoundCntL[1] & BIT(5)) && gbaWaveDigit >= 32)
                bank = !bank;

            // Read the current 4-bit sample from the wave RAM
            data[2] = gbaWaveRam[bank][(gbaWaveDigit % 32) / 2];
            if (gbaWaveDigit & 1)
                data[2] &= 0x0F;
            else
                data[2] >>= 4;

            // Run the length counter at 256Hz when enabled
            // A length of n plays for (256 - n) / 256 seconds, counting up like the tone channels
            if (gbaFrameSequencer % 128 == 0 && (gbaSoundCntX[2] & BIT(14))) {
                gbaSoundCntH[2] = (gbaSoundCntH[2] & ~0x00FF) | ((gbaSoundCntH[2] + 1) & 0x00FF);
                if ((gbaSoundCntH[2] & 0x00FF) == 0)
                    gbaMainSoundCntX &= ~BIT(2);
            }

            // Apply volume
            // If bit 15 is set, the volume shift is overridden and 75% is forced
            switch ((gbaSoundCntH[2] & 0xE000) >> 13) {
                case 0: data[2] >>= 4; break;
                case 1: data[2] >>= 0; break;
                case 2: data[2] >>= 1; break;
                case 3: data[2] >>= 2; break;
                default: data[2] = data[2] * 3 / 4; break;
            }

            // Convert the sample to an 8-bit value
            data[2] = (data[2] * 0x100 / 0xF);
        }

        // Run the noise channel
        if (gbaMainSoundCntX & BIT(3)) {
            // Decrement and reload the sound timer
            // Each reload advances the random generator, at 524288 Hz / r / 2^(s+1) with r = 0 as 0.5 (GBATEK): the
            // timer counts 4.19 MHz cycles, 128 to a 32768 Hz sample, and reloads with r * 16 (8 for 0) shifted by s
            gbaSoundTimers[3] -= 128;
            while ((gbaSoundTimers[3]) <= 0) {
                int divisor = (gbaSoundCntX[3] & 0x0007) * 16;
                if (divisor == 0) divisor = 8;
                gbaSoundTimers[3] += (divisor << ((gbaSoundCntX[3] & 0x00F0) >> 4));

                // Advance the random generator and save the carry bit to bit 15
                gbaNoiseValue &= ~BIT(15);
                if (gbaNoiseValue & BIT(0))
                    gbaNoiseValue = BIT(15) | ((gbaNoiseValue >> 1) ^ ((gbaSoundCntH[3] & BIT(3)) ? 0x60 : 0x6000));
                else
                    gbaNoiseValue >>= 1;
            }

            // Set the sample to low or high based on the last carry bits
            data[3] = (gbaNoiseValue & BIT(15)) ? 0x80 : -0x80;

            // Run the length counter at 256Hz when enabled
            // A length of n plays for (64 - n) / 256 seconds, counting up like the tone channels
            if (gbaFrameSequencer % 128 == 0 && (gbaSoundCntX[3] & BIT(14))) {
                gbaSoundCntH[3] = (gbaSoundCntH[3] & ~0x003F) | ((gbaSoundCntH[3] + 1) & 0x003F);
                if ((gbaSoundCntH[3] & 0x003F) == 0)
                    gbaMainSoundCntX &= ~BIT(3);
            }

            // Run the envelope timer at 64Hz
            if (gbaFrameSequencer == 448 && --gbaEnvTimers[2] <= 0) {
                if (gbaEnvTimers[2] == 0) {
                    // Adjust the envelope volume if the timer period was non-zero
                    if ((gbaSoundCntH[3] & BIT(11)) && gbaEnvelopes[2] < 15)
                        gbaEnvelopes[2]++;
                    else if (!(gbaSoundCntH[3] & BIT(11)) && gbaEnvelopes[2] > 0)
                        gbaEnvelopes[2]--;
                }
                else {
                    // The envelope seems to reset with a period of zero?
                    gbaEnvelopes[2] = (gbaSoundCntH[3] & 0xF000) >> 12;
                }

                // Reload the envelope timer
                gbaEnvTimers[2] = (gbaSoundCntH[3] & 0x0700) >> 8;
            }

            // Apply the envelope volume
            data[3] = data[3] * gbaEnvelopes[2] / 15;
        }

        // Mix the PSG channels
        // The maximum volume is +/-0x80 per channel
        for (int i = 0; i < 4; i++) {
            // Apply the DMA mixing volume
            switch (gbaMainSoundCntH & 0x0003) {
                case 0: data[i] >>= 2; break;
                case 1: data[i] >>= 1; break;
                case 2: data[i] >>= 0; break;
            }

            // Add the data to the samples
            if (gbaMainSoundCntL & BIT(12 + i))
                sampleLeft += data[i] * ((gbaMainSoundCntL & 0x0070) >> 4) / 7;
            if (gbaMainSoundCntL & BIT(8 + i))
                sampleRight += data[i] * (gbaMainSoundCntL & 0x0007) / 7;
        }

        // Mix FIFO channel A
        // The maximum volume is +/-0x200, achieved by shifting the data left by 2
        if (gbaMainSoundCntH & BIT(9))
            sampleLeft += gbaSampleA << ((gbaMainSoundCntH & BIT(2)) ? 2 : 1);
        if (gbaMainSoundCntH & BIT(8))
            sampleRight += gbaSampleA << ((gbaMainSoundCntH & BIT(2)) ? 2 : 1);

        // Mix FIFO channel B
        // The maximum volume is +/-0x200, achieved by shifting the data left by 2
        if (gbaMainSoundCntH & BIT(13))
            sampleLeft += gbaSampleB << ((gbaMainSoundCntH & BIT(3)) ? 2 : 1);
        if (gbaMainSoundCntH & BIT(12))
            sampleRight += gbaSampleB << ((gbaMainSoundCntH & BIT(3)) ? 2 : 1);

        // Increment the frame sequencer
        // The frame sequencer runs at 512Hz, and has 8 steps before repeating
        // Audio is generated at 32768Hz, so every multiple of 64 is a new step
        gbaFrameSequencer = (gbaFrameSequencer + 1) % 512;
    }

    // Apply sound bias and clipping, and expand samples to signed 16-bit
    sampleLeft = (std::max(0, std::min<int32_t>(0x3FF, sampleLeft + (gbaSoundBias & 0x3FF))) - 0x200) << 6;
    sampleRight = (std::max(0, std::min<int32_t>(0x3FF, sampleRight + (gbaSoundBias & 0x3FF))) - 0x200) << 6;
    pushSample(sampleLeft, sampleRight);
}

void Spu::runSamples() {
#ifdef PROFILE_EMU
    EP_START(spu);
    struct SpuTimer { uint32_t start; ~SpuTimer() { EP_ADD(EP_SPU, start); } } spuTimer = { spu };
#endif
    // Schedule the next batch of samples and finish this one
    core->schedule(NDS_SPU_SAMPLE, SPU_BATCH * 512 * 2);
    mixSamples(SPU_BATCH);
    batchEnd = core->globalCycles + SPU_BATCH * 512 * 2;
    batchDone = 0;
    mixing = true;
    prefetch();
    mixing = false;
}

void Spu::prefetch() {
    // Fetch the data each playing channel will read during the batch that starts now
    for (int i = 0; i < 16; i++) {
        fetchCount[i][0] = fetchCount[i][1] = 0;
        uint8_t format = (soundCnt[i] >> 29) & 0x3;
        if (!(enabled & BIT(i)) || format == 3) continue;

        // Count the bytes it can move through, with a sample to spare, at a byte a sample for ADPCM
        uint32_t period = 0x10000 - soundTmr[i];
        uint32_t size = std::min(FETCH_SIZE, (SPU_BATCH * 512 / period + 2) * (format == 1 ? 2 : 1) + 4);
        uint32_t end = soundSad[i] + (soundPnt[i] + soundLen[i]) * 4;
        uint32_t starts[2] = { soundCurrent[i], end };
        uint32_t sizes[2] = { std::min(size, end - std::min(end, soundCurrent[i])), 0 };
        if (sizes[0] < size && ((soundCnt[i] >> 27) & 0x3) == 1) { // Loop infinite
            starts[1] = soundSad[i] + soundPnt[i] * 4;
            sizes[1] = size - sizes[0];
        }

        // Copy whole words, keeping the bytes in order on any host
        for (int w = 0; w < 2; w++) {
            if (!sizes[w]) continue;
            uint32_t base = starts[w] & ~0x3;
            uint32_t words = std::min(FETCH_SIZE / 4, (starts[w] + sizes[w] - base + 3) >> 2);
            for (uint32_t j = 0; j < words; j++)
                writeLsb<uint32_t>(&fetchData[i][w][j * 4], core->memory.read<uint32_t>(1, base + j * 4));
            fetchAddress[i][w] = base;
            fetchCount[i][w] = words * 4;
        }
    }
}

template <typename T> T Spu::readData(int channel, uint32_t address) {
    // Read channel data from what was fetched ahead, or from memory if it wasn't
    // An address just before a window wraps the offset around, so it's checked against the count on its own first;
    // otherwise adding the size wraps it back to a small number with a 32-bit size_t, as on the Wii U
    for (int w = 0; w < 2; w++) {
        uint32_t offset = address - fetchAddress[channel][w];
        if (offset < fetchCount[channel][w] && fetchCount[channel][w] - offset >= sizeof(T))
            return readLsb<T>(&fetchData[channel][w][offset]);
    }
    return core->memory.read<T>(1, address);
}

void Spu::syncSamples(bool arm7) {
    // Make the samples due before a CPU's current time, the ARM7's for the sound registers, which only it can reach
    // A halted CPU keeps the time it stopped at, so anything reaching the sound then is at the current time
    Interpreter &cpu = core->interpreter[arm7];
    uint32_t now = cpu.halted ? core->globalCycles : cpu.cycles;
    if (now <= batchEnd - (SPU_BATCH - 1 - batchDone) * 512 * 2) return;
    uint32_t due = (now > batchEnd) ? SPU_BATCH : (SPU_BATCH - 1 - (batchEnd - now) / (512 * 2));
    mixSamples(due);
}

void Spu::resetCycles() {
    // Adjust the batch's end for a global cycle reset
    batchEnd -= std::min(core->globalCycles, batchEnd);
}

static inline int32_t scale128(int32_t value, int factor) {
    // Work out value * factor / 128 rounded toward zero, for a factor up to 128, without the 64-bit product it can need:
    // the low 7 bits of the value are multiplied apart from the rest, which keeps the result exact
    uint32_t size = (value < 0) ? -value : value;
    int32_t result = (size >> 7) * factor + (((size & 0x7F) * factor) >> 7);
    return (value < 0) ? -result : result;
}

void Spu::mixSamples(uint32_t due) {
    // Mix the batch's samples up to the given one, a channel at a time over all of them so each channel's settings are
    // worked out once; with capture on, a sample at a time instead, since capture writes memory that a channel can read
    // The sound's own reads and writes of capture buffers mustn't make samples due while they're being made
    if (mixing) return;
    mixing = true;
    while (batchDone < due) {
        uint32_t count = ((sndCapCnt[0] | sndCapCnt[1]) & BIT(7)) ? 1 : (due - batchDone);
        mixChannels(count);
        batchDone += count;
    }
    mixing = false;
}

void Spu::syncCapture(bool arm7) {
    // Make the samples due before a CPU reads or writes a capture buffer, since software processes captured sound in
    // place right behind the capture position; samples made late would otherwise write over what it already processed,
    // as Phantom Hourglass does with its echo, which then never dies away
    if (!mixing) syncSamples(arm7);
}

void Spu::watchCapture() {
    // Have the memory send CPU accesses to running capture buffers here first; a stopped capture's buffer is let go
    // only when its registers are written, since a one-shot capture stops while samples are being made
    for (int i = 0; i < 2; i++) {
        uint32_t size = (sndCapCnt[i] & BIT(7)) ? std::max<uint32_t>(1, sndCapLen[i]) * 4 : 0;
        core->memory.watchSound(i, sndCapDad[i], size);
    }
}

template <int format> void Spu::mixChannel(int i, uint32_t count, int32_t **outs) {
    // Mix a channel into the given sums for each sample: the mixer's, then its own for channels 1 and 3, where present
    int32_t *mixLeft = outs[0], *mixRight = outs[1], *keptLeft = outs[2], *keptRight = outs[3];
    uint32_t control = soundCnt[i];
    uint32_t loopStart = soundSad[i] + soundPnt[i] * 4;
    uint32_t end = loopStart + soundLen[i] * 4;
    bool loop = ((control & 0x18000000) >> 27 == 1);

    // The volume divider leaves 4 fractional bits and the volume factor 11; (data << 7) * factor / 128 is exactly
    // data * factor, so both are one multiplier
    int divShift = (control & 0x00000300) >> 8;
    if (divShift == 3) divShift++;
    int mulFactor = (control & 0x0000007F);
    if (mulFactor == 127) mulFactor++;
    int32_t volume = mulFactor << (4 - divShift);
    int panValue = (control & 0x007F0000) >> 16;
    if (panValue == 127) panValue++;

    for (uint32_t s = 0; s < count; s++) {
        int32_t data = 0;

        // Read the sample data
        if constexpr (format == 0) { // PCM8
            data = (int8_t)readData<uint8_t>(i, soundCurrent[i]) << 8;
        }
        else if constexpr (format == 1) { // PCM16
            data = (int16_t)readData<uint16_t>(i, soundCurrent[i]);
        }
        else if constexpr (format == 2) { // ADPCM
            data = adpcmValue[i];
        }
        else { // Pulse/Noise
            if (i >= 8 && i <= 13) { // Pulse waves
                // Set the sample to low or high depending on the position in the duty cycle
                uint8_t duty = 7 - ((control & 0x07000000) >> 24);
                data = (dutyCycles[i - 8] < duty) ? -0x7FFF : 0x7FFF;
            }
            else if (i >= 14) { // Noise
                // Set the sample to low or high depending on the carry bit (saved as bit 15)
                data = (noiseValues[i - 14] & BIT(15)) ? -0x7FFF : 0x7FFF;
            }
        }

        // Increment the timer for the length of a sample
        // The SPU runs at 16756991Hz with a sample rate of 32768Hz
        // 16756991 / 32768 = ~512 cycles per sample
        soundTimers[i] += 512;
        bool overflow = (soundTimers[i] < 512);
        bool ended = false;

        // Handle timer overflow
        while (overflow) {
            // Reload the timer
            soundTimers[i] += soundTmr[i];
            overflow = (soundTimers[i] < soundTmr[i]);

            if constexpr (format == 0 || format == 1) { // PCM8/PCM16
                // Increment the data pointer by the size of one sample
                soundCurrent[i] += 1 + format;
            }
            else if constexpr (format == 2) { // ADPCM
                // Save the ADPCM values at the loop position
                if (soundCurrent[i] == loopStart && !adpcmToggle[i]) {
                    adpcmLoopValue[i] = adpcmValue[i];
                    adpcmLoopIndex[i] = adpcmIndex[i];
                }

                // Get the 4-bit ADPCM data
                uint8_t adpcmData = readData<uint8_t>(i, soundCurrent[i]);
                adpcmData = adpcmToggle[i] ? ((adpcmData & 0xF0) >> 4) : (adpcmData & 0x0F);

                // Apply the sample difference, clamping it to a 16-bit range
                int32_t value = adpcmValue[i] + adpcmDiffs[adpcmIndex[i]][adpcmData];
                if (value > 0x7FFF) value = 0x7FFF;
                else if (value < -0x7FFF && !(adpcmData & 0x8)) value = -0x7FFF;
                adpcmValue[i] = value;

                // Move to the next index
                adpcmIndex[i] = adpcmNext[adpcmIndex[i]][adpcmData & 0x7];

                // Move to the next 4-bit ADPCM data
                adpcmToggle[i] = !adpcmToggle[i];
                if (!adpcmToggle[i]) soundCurrent[i]++;
            }
            else { // Pulse/Noise
                if (i >= 8 && i <= 13) { // Pulse waves
                    // Increment the duty cycle counter
                    dutyCycles[i - 8] = (dutyCycles[i - 8] + 1) % 8;
                }
                else if (i >= 14) { // Noise
                    // Clear the previous saved carry bit
                    noiseValues[i - 14] &= ~BIT(15);

                    // Advance the random generator and save the carry bit to bit 15
                    if (noiseValues[i - 14] & BIT(0))
                        noiseValues[i - 14] = BIT(15) | ((noiseValues[i - 14] >> 1) ^ 0x6000);
                    else
                        noiseValues[i - 14] >>= 1;
                }
            }

            // Repeat or end the sound if the end of the data is reached
            if (format != 3 && soundCurrent[i] >= end) {
                if (loop) { // Loop infinite
                    soundCurrent[i] = soundSad[i] + soundPnt[i] * 4;

                    // Restore the ADPCM values from the loop position
                    if constexpr (format == 2) {
                        adpcmValue[i] = adpcmLoopValue[i];
                        adpcmIndex[i] = adpcmLoopIndex[i];
                        adpcmToggle[i] = false;
                    }
                }
                else { // One-shot
                    soundCnt[i] &= ~BIT(31);
                    enabled &= ~BIT(i);
                    ended = true;
                    break;
                }
            }
        }


        // Apply the volume and panning
        // The samples are now rounded to 8 fractional bits
        data *= volume;
        int32_t dataLeft = scale128(data, 128 - panValue) >> 3;
        int32_t dataRight = scale128(data, panValue) >> 3;
        if (keptLeft) {
            keptLeft[s] = dataLeft;
            keptRight[s] = dataRight;
        }
        if (mixLeft) {
            mixLeft[s] += dataLeft;
            mixRight[s] += dataRight;
        }

        // A sound that ends still plays the sample it ended on, then nothing more
        if (ended) break;
    }
}

void Spu::mixChannels(uint32_t count) {
    // Push dummy samples if disabled
    if (!Settings::emulateAudio) {
        for (uint32_t s = 0; s < count; s++)
            pushSample(0, 0);
        return;
    }

    // Mix the sound channels
    // Samples are at most 16 bits, so channel values stay within 27 bits and the mix of 16 within 32
    int32_t mixersLeft[SPU_BATCH] = {}, mixersRight[SPU_BATCH] = {};
    int32_t channelsLeft[2][SPU_BATCH] = {}, channelsRight[2][SPU_BATCH] = {};
    for (int i = 0; enabled >> i; i++) {
        // Skip disabled channels
        if (!(enabled & BIT(i))) continue;
        uint8_t format = (soundCnt[i] >> 29) & 0x3;

        // Channels 1 and 3 are kept for the output selection, and left out of the mixer if redirected
        bool kept = (i == 1 || i == 3);
        bool mixed = !kept || !(mainSoundCnt & BIT(12 + (i >> 1)));
        int32_t *outs[4] = { mixed ? mixersLeft : nullptr, mixed ? mixersRight : nullptr,
            kept ? channelsLeft[i >> 1] : nullptr, kept ? channelsRight[i >> 1] : nullptr };
        switch (format) {
            case 0: mixChannel<0>(i, count, outs); break;
            case 1: mixChannel<1>(i, count, outs); break;
            case 2: mixChannel<2>(i, count, outs); break;
            case 3: mixChannel<3>(i, count, outs); break;
        }
    }

    for (uint32_t s = 0; s < count; s++) {
        int32_t mixerLeft = mixersLeft[s], mixerRight = mixersRight[s];
        int32_t channelLeft[2] = { channelsLeft[0][s], channelsLeft[1][s] };
        int32_t channelRight[2] = { channelsRight[0][s], channelsRight[1][s] };

        // Capture sound
        for (int i = 0; i < 2; i++) {
            // Skip disabled capture channels
            if (!(sndCapCnt[i] & BIT(7)))
                continue;

            // Increment the timer for the length of a sample
            sndCapTimers[i] += 512;
            bool overflow = (sndCapTimers[i] < 512);

            // Handle timer overflow
            while (overflow) {
                // Reload the timer
                sndCapTimers[i] += soundTmr[1 + (i << 1)];
                overflow = (sndCapTimers[i] < soundTmr[1 + (i << 1)]);

                // Get a sample from the mixer, clamped to be within range
                int32_t sample = ((i == 0) ? mixerLeft : mixerRight);
                if (sample > 0x7FFFFF) sample = 0x7FFFFF;
                if (sample < -0x800000) sample = -0x800000;

                // Write a sample to the buffer
                if (sndCapCnt[i] & BIT(3)) { // PCM8
                    core->memory.write<uint8_t>(1, sndCapCurrent[i], sample >> 16);
                    sndCapCurrent[i]++;
                }
                else { // PCM16
                    core->memory.write<uint16_t>(1, sndCapCurrent[i], sample >> 8);
                    sndCapCurrent[i] += 2;
                }

                // Repeat or end the capture if the end of the buffer is reached
                if (sndCapCurrent[i] >= sndCapDad[i] + sndCapLen[i] * 4) {
                    if (sndCapCnt[i] & BIT(2)) { // One-shot
                        sndCapCnt[i] &= ~BIT(7);
                        continue;
                    }
                    else { // Loop
                        sndCapCurrent[i] = sndCapDad[i];
                    }
                }
            }
        }

        // Get the left output sample
        int64_t sampleLeft;
        switch ((mainSoundCnt & 0x0300) >> 8) { // Left output selection
            case 0: sampleLeft = mixerLeft; break; // Mixer
            case 1: sampleLeft = channelLeft[0]; break; // Channel 1
            case 2: sampleLeft = channelLeft[1]; break; // Channel 3
            case 3: sampleLeft = channelLeft[0] + channelLeft[1]; break; // Channel 1 + 3
        }

        // Get the right output sample
        int64_t sampleRight;
        switch ((mainSoundCnt & 0x0C00) >> 10) { // Right output selection
            case 0: sampleRight = mixerRight; break; // Mixer
            case 1: sampleRight = channelRight[0]; break; // Channel 1
            case 2: sampleRight = channelRight[1]; break; // Channel 3
            case 3: sampleRight = channelRight[0] + channelRight[1]; break; // Channel 1 + 3
        }

        // Apply the master volume
        // The samples are now rounded to no fractional bits
        int masterVol = (mainSoundCnt & 0x007F);
        if (masterVol == 127) masterVol++;
        sampleLeft = scale128(sampleLeft, masterVol) >> 8;
        sampleRight = scale128(sampleRight, masterVol) >> 8;

        // Process samples depending on audio settings
        if (Settings::audio16Bit) {
            // Apply sound bias and clipping, and convert to signed 16-bit
            sampleLeft = (std::max(0, std::min<int32_t>(0xFFFF, sampleLeft + (soundBias << 6))) - 0x8000);
            sampleRight = (std::max(0, std::min<int32_t>(0xFFFF, sampleRight + (soundBias << 6))) - 0x8000);
        }
        else {
            // Convert to 10-bit, apply sound bias and clipping, and expand to signed 16-bit
            sampleLeft = (std::max(0, std::min<int32_t>(0x3FF, (sampleLeft >> 6) + soundBias)) - 0x200) << 6;
            sampleRight = (std::max(0, std::min<int32_t>(0x3FF, (sampleRight >> 6) + soundBias)) - 0x200) << 6;
        }

        // On a DSi, the output is shared with the DSP in the ratio SNDEXCNT sets, and can be muted or turned off there
        if (core->dsiMode) {
            uint16_t sndExCnt = core->dsiMic.readSndExCnt();
            int16_t dsp[2];
            core->dsiDsp.takeSample(dsp);
            int ratio = std::min(8, sndExCnt & 0xF);
            if ((sndExCnt & 0xC000) != 0x8000) {
                sampleLeft = sampleRight = 0;
            }
            else if (ratio != 8) {
                sampleLeft = (sampleLeft * ratio + dsp[0] * (8 - ratio)) >> 3;
                sampleRight = (sampleRight * ratio + dsp[1] * (8 - ratio)) >> 3;
            }

            // The amplifier after it follows the MCU's volume level, scaled evenly from silent at 0 to full at 31 as
            // melonDS's volume sync does
            int volume = core->i2c.volume();
            if (volume != 0x1F) {
                sampleLeft = sampleLeft * volume / 0x1F;
                sampleRight = sampleRight * volume / 0x1F;
            }
        }
        pushSample(sampleLeft, sampleRight);
    }
}

void Spu::pushSample(int16_t sampleLeft, int16_t sampleRight) {
#ifdef AUDIO_CAPTURE
    FrameLog::audioProduced((sampleRight << 16) | (sampleLeft & 0xFFFF));
#endif
    // When syncing to the display, add the samples to the ring buffer, dropping them if it's full
    if (Settings::syncToDisplay && Settings::fpsLimiter) {
        uint32_t head = ringHead.load(std::memory_order_relaxed), tail = ringTail.load(std::memory_order_acquire);
        if (head - tail < RING_SIZE) {
            ring[head % RING_SIZE] = (sampleRight << 16) | (sampleLeft & 0xFFFF);
            ringHead.store(head + 1, std::memory_order_release);
        }
        return;
    }

    // Write the samples to the buffer
    if (!bufferSize) return;
    bufferIn[bufferPointer++] = (sampleRight << 16) | (sampleLeft & 0xFFFF);
    if (bufferPointer != bufferSize) return;

    // Wait until the buffer has been played, keeping the emulator throttled to 60 FPS
    // Synchronizing to the audio eliminites the potential for nasty audio crackles
    if (Settings::fpsLimiter == 2) { // Accurate
        std::chrono::steady_clock::time_point waitTime = std::chrono::steady_clock::now();
        while (ready.load() && std::chrono::steady_clock::now() - waitTime <= std::chrono::microseconds(1000000));
    }
    else if (Settings::fpsLimiter == 1) { // Light
        std::unique_lock<std::mutex> lock(mutex1);
        HB_SET(HB_EMU_WAIT, 4);
        cond1.wait_for(lock, std::chrono::microseconds(1000000), [&]{ return !ready.load(); });
        HB_SET(HB_EMU_WAIT, 0);
    }

    // Swap the buffers
    SWAP(bufferOut, bufferIn);

    { // Signal that the buffer is ready to play
        std::lock_guard<std::mutex> guard(mutex2);
        ready.store(true);
        cond2.notify_one();
    }

    // Reset the buffer pointer
    bufferPointer = 0;
}

void Spu::startChannel(int channel) {
    // Reload the channel's internal registers, reading from memory until the next batch fetches ahead again
    fetchCount[channel][0] = fetchCount[channel][1] = 0;
    soundCurrent[channel] = soundSad[channel];
    soundTimers[channel] = soundTmr[channel];

    switch ((soundCnt[channel] & 0x60000000) >> 29) { // Format
    case 2: { // ADPCM
        // Read the ADPCM header
        uint32_t header = core->memory.read<uint32_t>(1, soundSad[channel]);
        adpcmValue[channel] = (int16_t)header;
        adpcmIndex[channel] = (header & 0x007F0000) >> 16;
        if (adpcmIndex[channel] > 88) adpcmIndex[channel] = 88;
        adpcmToggle[channel] = false;
        soundCurrent[channel] += 4;
        break;
    }

    case 3: // Pulse/Noise
        // Reset the pulse or noise values
        if (channel >= 8 && channel <= 13) // Pulse waves
            dutyCycles[channel - 8] = 0;
        else if (channel >= 14) // Noise
            noiseValues[channel - 14] = 0x7FFF;
        break;
    }

    // Enable the channel
    enabled |= BIT(channel);
}

void Spu::gbaFifoTimer(int timer) {
    if (((gbaMainSoundCntH & BIT(10)) >> 10) == uint32_t(timer)) { // FIFO A
        // Get a new sample
        if (!gbaFifos[0].empty()) {
            gbaSampleA = gbaFifos[0].front();
            gbaFifos[0].pop_front();
        }

        // Request more data from the DMA if half empty
        if (gbaFifos[0].size() <= 16)
            core->dma[1].trigger(3, 0x02);
    }

    if (((gbaMainSoundCntH & BIT(14)) >> 14) == uint32_t(timer)) { // FIFO B
        // Get a new sample
        if (!gbaFifos[1].empty()) {
            gbaSampleB = gbaFifos[1].front();
            gbaFifos[1].pop_front();
        }

        // Request more data from the DMA if half empty
        if (gbaFifos[1].size() <= 16)
            core->dma[1].trigger(3, 0x04);
    }
}

void Spu::writeGbaSoundCntL(int channel, uint8_t value) {
    // Write to one of the GBA SOUNDCNT_L registers
    if (!(gbaMainSoundCntX & BIT(7))) return;
    uint8_t mask = (channel == 0) ? 0x7F : 0xE0;
    gbaSoundCntL[channel / 2] = (gbaSoundCntL[channel / 2] & ~mask) | (value & mask);
}

void Spu::writeGbaSoundCntH(int channel, uint16_t mask, uint16_t value) {
    // Write to one of the GBA SOUNDCNT_H registers
    if (!(gbaMainSoundCntX & BIT(7))) return;
    switch (channel) {
        case 2: mask &= 0xE0FF; break;
        case 3: mask &= 0xFF3F; break;
    }
    gbaSoundCntH[channel] = (gbaSoundCntH[channel] & ~mask) | (value & mask);
}

void Spu::writeGbaSoundCntX(int channel, uint16_t mask, uint16_t value) {
    // Write to one of the GBA SOUNDCNT_X registers
    if (!(gbaMainSoundCntX & BIT(7))) return;
    mask &= (channel == 3) ? 0x40FF : 0x47FF;
    gbaSoundCntX[channel] = (gbaSoundCntX[channel] & ~mask) | (value & mask);

    // Restart the channel if audio emulation is enabled
    if (!Settings::emulateAudio || !(value & BIT(15))) return;
    gbaMainSoundCntX |= BIT(channel);
    if (channel < 2) { // Tone
        if (channel == 0) gbaSweepTimer = (gbaSoundCntL[0] & 0x70) >> 4;
        gbaEnvelopes[channel] = (gbaSoundCntH[channel] & 0xF000) >> 12;
        gbaEnvTimers[channel] = (gbaSoundCntH[channel] & 0x0700) >> 8;
        gbaSoundTimers[channel] = 2048 - (gbaSoundCntX[channel] & 0x07FF);
    }
    else if (channel == 2) { // Wave
        gbaWaveDigit = 0;
        gbaSoundTimers[2] = 2048 - (gbaSoundCntX[2] & 0x07FF);
    }
    else { // Noise
        gbaNoiseValue = (gbaSoundCntH[3] & BIT(3)) ? 0x40 : 0x4000;
        gbaEnvelopes[2] = (gbaSoundCntH[3] & 0xF000) >> 12;
        gbaEnvTimers[2] = (gbaSoundCntH[3] & 0x0700) >> 8;

        int divisor = (gbaSoundCntX[3] & 0x0007) * 16;
        if (divisor == 0) divisor = 8;
        gbaSoundTimers[3] = (divisor << ((gbaSoundCntX[3] & 0x00F0) >> 4));
    }
}

void Spu::writeGbaMainSoundCntL(uint16_t mask, uint16_t value) {
    // Write to the main GBA SOUNDCNT_L register
    if (!(gbaMainSoundCntX & BIT(7))) return;
    mask &= 0xFF77;
    gbaMainSoundCntL = (gbaMainSoundCntL & ~mask) | (value & mask);
}

void Spu::writeGbaMainSoundCntH(uint16_t mask, uint16_t value) {
    // Write to the main GBA SOUNDCNT_H register
    mask &= 0x770F;
    gbaMainSoundCntH = (gbaMainSoundCntH & ~mask) | (value & mask);

    // Empty FIFO A if requested
    if (value & BIT(11)) {
        while (!gbaFifos[0].empty())
            gbaFifos[0].pop_front();
    }

    // Empty FIFO B if requested
    if (value & BIT(15)) {
        while (!gbaFifos[1].empty())
            gbaFifos[1].pop_front();
    }
}

void Spu::writeGbaMainSoundCntX(uint8_t value) {
    // Write to the main GBA SOUNDCNT_X register
    gbaMainSoundCntX = (gbaMainSoundCntX & ~0x80) | (value & 0x80);

    // Reset the PSG channels when disabled
    if (!(gbaMainSoundCntX & BIT(7))) {
        for (int i = 0; i < 4; i++) {
            if (i < 2) gbaSoundCntL[i] = 0;
            gbaSoundCntH[i] = 0;
            gbaSoundCntX[i] = 0;
        }
        gbaMainSoundCntL = 0;
        gbaMainSoundCntX &= ~0x0F;
        gbaFrameSequencer = 0;
    }
}

void Spu::writeGbaSoundBias(uint16_t mask, uint16_t value) {
    // Write to the GBA SOUNDBIAS register
    mask &= 0xC3FE;
    gbaSoundBias = (gbaSoundBias & ~mask) | (value & mask);
}

void Spu::writeGbaWaveRam(int index, uint8_t value) {
    // Write to the currently inactive GBA wave RAM bank
    gbaWaveRam[!(gbaSoundCntL[1] & BIT(6))][index] = value;
}

void Spu::writeGbaFifoA(uint32_t mask, uint32_t value) {
    // Push PCM8 data to the GBA sound FIFO A
    for (int i = 0; i < 32; i += 8)
        if (gbaFifos[0].size() < 32 && (mask & (0xFF << i)))
            gbaFifos[0].push_back(value >> i);
}

void Spu::writeGbaFifoB(uint32_t mask, uint32_t value) {
    // Push PCM8 data to the GBA sound FIFO B
    for (int i = 0; i < 32; i += 8)
        if (gbaFifos[1].size() < 32 && (mask & (0xFF << i)))
            gbaFifos[1].push_back(value >> i);
}

void Spu::writeSoundCnt(int channel, uint32_t mask, uint32_t value) {
    syncSamples();
    // Prevent channels from starting if audio emulation is disabled
    if (!Settings::emulateAudio) value &= ~BIT(31);
    bool enable = (!(soundCnt[channel] & BIT(31)) && (value & mask & BIT(31)));

    // Write to one of the SOUNDCNT registers
    mask &= 0xFF7F837F;
    soundCnt[channel] = (soundCnt[channel] & ~mask) | (value & mask);

    // Start the channel if the enable bit changes from 0 to 1 and the other conditions are met
    if (enable && (mainSoundCnt & BIT(15)) && (soundSad[channel] != 0 || ((soundCnt[channel] & 0x60000000) >> 29) == 3))
        startChannel(channel);
    else if (!(soundCnt[channel] & BIT(31)))
        enabled &= ~BIT(channel);
}

void Spu::writeSoundSad(int channel, uint32_t mask, uint32_t value) {
    syncSamples();
    // Write to one of the SOUNDSAD registers
    mask &= 0x07FFFFFC;
    soundSad[channel] = (soundSad[channel] & ~mask) | (value & mask);

    // Restart the channel if the source address is valid and the other conditions are met
    if (((soundCnt[channel] & 0x60000000) >> 29) != 3) { // Not pulse/noise
        if (soundSad[channel] != 0 && (mainSoundCnt & BIT(15)) && (soundCnt[channel] & BIT(31)))
            startChannel(channel);
        else
            enabled &= ~BIT(channel);
    }
}

void Spu::writeSoundTmr(int channel, uint16_t mask, uint16_t value) {
    syncSamples();
    // Write to one of the SOUNDTMR registers
    soundTmr[channel] = (soundTmr[channel] & ~mask) | (value & mask);
}

void Spu::writeSoundPnt(int channel, uint16_t mask, uint16_t value) {
    syncSamples();
    // Write to one of the SOUNDPNT registers, which moves the loop start the channel might have fetched from
    soundPnt[channel] = (soundPnt[channel] & ~mask) | (value & mask);
    fetchCount[channel][1] = 0;
}

void Spu::writeSoundLen(int channel, uint32_t mask, uint32_t value) {
    syncSamples();
    // Write to one of the SOUNDLEN registers
    mask &= 0x003FFFFF;
    soundLen[channel] = (soundLen[channel] & ~mask) | (value & mask);
    fetchCount[channel][0] = fetchCount[channel][1] = 0;
}

void Spu::writeMainSoundCnt(uint16_t mask, uint16_t value) {
    syncSamples();
    // Write to the main SOUNDCNT register
    bool enable = (!(mainSoundCnt & BIT(15)) && (value & BIT(15)));
    mask &= 0xBF7F;
    mainSoundCnt = (mainSoundCnt & ~mask) | (value & mask);

    if (enable) {
        // Start the channels if the enable bit changes from 0 to 1 and the other conditions are met
        for (int i = 0; i < 16; i++) {
            if ((soundCnt[i] & BIT(31)) && (soundSad[i] != 0 || ((soundCnt[i] & 0x60000000) >> 29) == 3))
                startChannel(i);
        }
    }
    else if (!(mainSoundCnt & BIT(15))) {
        // Disable all channels if the master enable is turned off
        enabled = 0;
    }
}

void Spu::writeSoundBias(uint16_t mask, uint16_t value) {
    syncSamples();
    // Write to the SOUNDBIAS register
    mask &= 0x03FF;
    soundBias = (soundBias & ~mask) | (value & mask);
}

void Spu::writeSndCapCnt(int channel, uint8_t value) {
    syncSamples();
    // Start the capture if the enable bit changes from 0 to 1
    if (!(sndCapCnt[channel] & BIT(7)) && (value & BIT(7))) {
        sndCapCurrent[channel] = sndCapDad[channel];
        sndCapTimers[channel] = soundTmr[1 + (channel << 1)];
    }

    // Write to one of the SNDCAPCNT registers
    sndCapCnt[channel] = (value & 0x8F);
    watchCapture();
}

void Spu::writeSndCapDad(int channel, uint32_t mask, uint32_t value) {
    syncSamples();
    // Write to one of the SNDCAPDAD registers
    mask &= 0x07FFFFFC;
    sndCapDad[channel] = (sndCapDad[channel] & ~mask) | (value & mask);

    // Restart the capture
    sndCapCurrent[channel] = sndCapDad[channel];
    sndCapTimers[channel] = soundTmr[1 + (channel << 1)];
    watchCapture();
}

void Spu::writeSndCapLen(int channel, uint16_t mask, uint16_t value) {
    syncSamples();
    // Write to one of the SNDCAPLEN registers
    sndCapLen[channel] = (sndCapLen[channel] & ~mask) | (value & mask);
    watchCapture();
}

uint8_t Spu::readGbaSoundCntL(int channel) {
    // Read from one of the GBA SOUNDCNT_L registers
    // There are only two of these, on channels 0 and 2
    return gbaSoundCntL[channel / 2];
}

uint16_t Spu::readGbaSoundCntH(int channel) {
    // Read from one of the GBA SOUNDCNT_H registers
    // The sound length is write-only, so mask it out
    return gbaSoundCntH[channel] & ~((channel == 2) ? 0x00FF : 0x003F);

}
uint16_t Spu::readGbaSoundCntX(int channel) {
    // Read from one of the GBA SOUNDCNT_X registers
    // The frequency is write-only, so mask it out
    return gbaSoundCntX[channel] & ~((channel == 3) ? 0x0000 : 0x07FF);
}

uint8_t Spu::readGbaWaveRam(int index) {
    // Read from the currently inactive GBA wave RAM bank
    return gbaWaveRam[!(gbaSoundCntL[1] & BIT(6))][index];
}
