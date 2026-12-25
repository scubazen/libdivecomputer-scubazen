/*
 * SCUBAzen adapter for libdivecomputer
 *
 * Copyright (C) 2026 SCUBAzen, LLC
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston,
 * MA 02110-1301 USA
 */

// SCUBAzen's adapter for libdivecomputer's blocking custom stream.
// Only the worker waits. The phone delivers one packet per notification.
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <libdivecomputer/ble.h>
#include <libdivecomputer/custom.h>
#include <libdivecomputer/descriptor.h>
#include <libdivecomputer/device.h>
#include <libdivecomputer/parser.h>

#define QUEUE_SIZE 128
#define PACKET_SIZE 514

typedef struct {
    unsigned char data[PACKET_SIZE];
    size_t size;
} packet_t;

typedef void (*write_callback_t)(int, const unsigned char *, size_t);
typedef void (*summary_callback_t)(const int *, unsigned int, double, unsigned int,
                                   const unsigned char *, unsigned int,
                                   const unsigned int *, unsigned int,
                                   double, double, const double *);

// The rest of what a dive says about itself, in this order, NAN where the
// computer gave nothing. reading.dart reads them by the same indices.
enum {
    EXTRA_OXYGEN,      // starting gas, fraction
    EXTRA_HELIUM,      // starting gas, fraction
    EXTRA_BEGIN_BAR,   // first tank
    EXTRA_END_BAR,
    EXTRA_VOLUME_L,    // water capacity
    EXTRA_WORK_BAR,
    EXTRA_SALT,        // 1 salt, 0 fresh
    EXTRA_SURFACE_BAR, // atmospheric pressure at the surface
    EXTRA_AIR_C,       // surface temperature
    EXTRA_DECO,        // 1 when the computer called a decompression stop
    EXTRA_LATITUDE,
    EXTRA_LONGITUDE,
    EXTRA_COUNT
};

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    dc_status_t error;
    int timeout_ms;
    int writing;
    int poll_reads;
    packet_t reply;
    packet_t packets[QUEUE_SIZE];
    size_t head, count;
    write_callback_t send;
    summary_callback_t summary;
    dc_device_t *device;
    dc_status_t parse_status;
    unsigned int dives, limit, serial;
} session_t;

session_t *sz_ble_create(void) {
    session_t *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    if (pthread_mutex_init(&s->lock, NULL)) {
        free(s);
        return NULL;
    }
    if (pthread_cond_init(&s->changed, NULL)) {
        pthread_mutex_destroy(&s->lock);
        free(s);
        return NULL;
    }
    s->timeout_ms = 3000;
    return s;
}

void sz_ble_destroy(session_t *s) {
    pthread_cond_destroy(&s->changed);
    pthread_mutex_destroy(&s->lock);
    free(s);
}

void sz_ble_cancel(session_t *s) {
    pthread_mutex_lock(&s->lock);
    s->error = DC_STATUS_CANCELLED;
    pthread_cond_signal(&s->changed);
    pthread_mutex_unlock(&s->lock);
}

void sz_ble_receive(session_t *s, const unsigned char *data, size_t size) {
    pthread_mutex_lock(&s->lock);
    if (!size || size > PACKET_SIZE || s->count == QUEUE_SIZE) {
        s->error = DC_STATUS_PROTOCOL;
    } else {
        packet_t *p = &s->packets[(s->head + s->count) % QUEUE_SIZE];
        memcpy(p->data, data, size);
        p->size = size;
        s->count++;
    }
    pthread_cond_signal(&s->changed);
    pthread_mutex_unlock(&s->lock);
}

void sz_ble_written(session_t *s, const unsigned char *data, size_t size) {
    pthread_mutex_lock(&s->lock);
    if (size > PACKET_SIZE) {
        s->error = DC_STATUS_PROTOCOL;
    } else {
        if (size) memcpy(s->reply.data, data, size);
        s->reply.size = size;
    }
    s->writing = 0;
    pthread_cond_signal(&s->changed);
    pthread_mutex_unlock(&s->lock);
}

// Called with the mutex held. A notification may arrive before write completion.
static dc_status_t wait_for_io(session_t *s, int writing, int ms) {
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += ms / 1000;
    until.tv_nsec += (ms % 1000) * 1000000L;
    until.tv_sec += until.tv_nsec / 1000000000L;
    until.tv_nsec %= 1000000000L;
    while (!s->error && (writing ? s->writing : !s->count)) {
        int rc = pthread_cond_timedwait(&s->changed, &s->lock, &until);
        // Drivers can retry a read. A late write acknowledgement, however,
        // cannot be distinguished from completion of a subsequent write.
        if (rc == ETIMEDOUT && !writing && !s->error) {
            if (s->count) break;
            return DC_STATUS_TIMEOUT;
        }
        if (s->error) break;
        if (rc) s->error = rc == ETIMEDOUT ? DC_STATUS_TIMEOUT : DC_STATUS_IO;
    }
    return s->error;
}

// One synchronous driver request at a time. Replies stay separate from
// unsolicited notifications. Never pass a driver-owned pointer across isolates.
enum { WRITE, NAME, PIN, LOAD_CODE, SAVE_CODE, CHARACTERISTIC, POLL };

static dc_status_t exchange(session_t *s, int op, const void *input, size_t length,
                            void *output, size_t capacity, size_t *actual) {
    pthread_mutex_lock(&s->lock);
    if (!s->error) {
        s->writing = 1;
        pthread_mutex_unlock(&s->lock);
        s->send(op, input, length);
        pthread_mutex_lock(&s->lock);
    }
    // A late acknowledgement ends the session, so it never shares a
    // driver's read timeout: some set one second, less than a slow GATT write.
    int ms = s->timeout_ms < 5000 ? 5000 : s->timeout_ms;
    if (op == PIN) ms = 90000;
    else if (op != WRITE && op != POLL) ms = 12000;
    dc_status_t rc = wait_for_io(s, 1, ms);
    if (!rc) {
        size_t n = s->reply.size;
        if (n > capacity || (actual ? !n : n != capacity)) {
            rc = DC_STATUS_PROTOCOL;
        } else {
            if (n) memcpy(output, s->reply.data, n);
            if (actual) *actual = n;
        }
    }
    memset(&s->reply, 0, sizeof(s->reply));
    pthread_mutex_unlock(&s->lock);
    return rc;
}

static dc_status_t control(void *user, unsigned int request, void *data, size_t size) {
    switch (request) {
    case DC_IOCTL_BLE_GET_NAME:
        return exchange(user, NAME, NULL, 0, data, size, NULL);
    case DC_IOCTL_BLE_GET_PINCODE:
        return exchange(user, PIN, NULL, 0, data, size, NULL);
    case DC_IOCTL_BLE_GET_ACCESSCODE:
        return exchange(user, LOAD_CODE, NULL, 0, data, size, NULL);
    case DC_IOCTL_BLE_SET_ACCESSCODE:
        return exchange(user, SAVE_CODE, data, size, NULL, 0, NULL);
    case DC_IOCTL_BLE_CHARACTERISTIC_READ:
        if (size <= sizeof(dc_ble_uuid_t)) return DC_STATUS_INVALIDARGS;
        return exchange(user, CHARACTERISTIC, data, sizeof(dc_ble_uuid_t),
            (unsigned char *)data + sizeof(dc_ble_uuid_t), size - sizeof(dc_ble_uuid_t), NULL);
    default:
        return DC_STATUS_UNSUPPORTED;
    }
}

static dc_status_t read_packet(void *user, void *data, size_t size, size_t *actual) {
    session_t *s = user;
    if (s->poll_reads) return exchange(s, POLL, NULL, 0, data, size, actual);
    pthread_mutex_lock(&s->lock);
    dc_status_t rc = wait_for_io(s, 0, s->timeout_ms);
    if (rc == DC_STATUS_SUCCESS) {
        packet_t *p = &s->packets[s->head];
        if (p->size > size) {
            rc = DC_STATUS_PROTOCOL;
        } else {
            memcpy(data, p->data, p->size);
            *actual = p->size;
            s->head = (s->head + 1) % QUEUE_SIZE;
            s->count--;
        }
    }
    pthread_mutex_unlock(&s->lock);
    return rc;
}

static dc_status_t write_packet(void *user, const void *data, size_t size, size_t *actual) {
    dc_status_t rc = exchange(user, WRITE, data, size, NULL, 0, NULL);
    if (!rc) *actual = size;
    return rc;
}

static dc_status_t set_timeout(void *user, int ms) {
    session_t *s = user;
    s->timeout_ms = ms > 0 ? ms : 3000;
    return DC_STATUS_SUCCESS;
}

// Drivers use this as "wait until the computer answers". A polled transport
// has no queue to watch, so its next read does the waiting.
static dc_status_t poll_input(void *user, int timeout) {
    session_t *s = user;
    if (s->poll_reads) return DC_STATUS_SUCCESS;
    pthread_mutex_lock(&s->lock);
    dc_status_t rc = s->error;
    if (!rc && !s->count)
        rc = timeout ? wait_for_io(s, 0, timeout < 0 ? 60000 : timeout) : DC_STATUS_TIMEOUT;
    pthread_mutex_unlock(&s->lock);
    return rc;
}

static dc_status_t purge(void *user, dc_direction_t direction) {
    session_t *s = user;
    pthread_mutex_lock(&s->lock);
    if (direction & DC_DIRECTION_INPUT) s->count = 0;
    pthread_mutex_unlock(&s->lock);
    return DC_STATUS_SUCCESS;
}

static dc_status_t delay(void *user, unsigned int ms) {
    struct timespec duration = {ms / 1000, (ms % 1000) * 1000000L};
    return nanosleep(&duration, NULL) == 0 ? DC_STATUS_SUCCESS : DC_STATUS_IO;
}

static void device_info(dc_device_t *device, dc_event_type_t type,
                        const void *data, void *user) {
    session_t *s = user;
    if (type == DC_EVENT_DEVINFO && data)
        s->serial = ((const dc_event_devinfo_t *)data)->serial;
}

// Keep measured pairs only. Halve the sample density when the buffer fills,
// retaining the final point and bounding memory even on high-frequency logs.
typedef struct {
    unsigned int time, stride, seen, count;
    unsigned int pairs[512 * 2];
    unsigned int last_time, last_depth;
    int timed, invalid;
    // Water temperature, from readings taken below a metre: above it the
    // computer is reading the air. Kept apart from the profile, so a profile
    // refused for a bad depth still gives its temperatures.
    double depth_m, temp_sum, temp_min;
    unsigned int temp_count;
    // The first gas the dive breathed, the first tank's pressures as sampled
    // (some drivers give tank pressure only this way), a decompression stop
    // called, and the first GPS fix.
    unsigned int gasmix, pressure_tank;
    int has_gasmix, has_pressure, deco, has_location;
    double first_bar, last_bar;
    dc_location_t location;
} profile_t;

static void sample(dc_sample_type_t type, const dc_sample_value_t *value, void *user) {
    profile_t *p = user;
    if (type == DC_SAMPLE_DEPTH) p->depth_m = value->depth;
    if (type == DC_SAMPLE_TEMPERATURE && p->depth_m >= 1.0 &&
        isfinite(value->temperature)) {
        if (!p->temp_count || value->temperature < p->temp_min)
            p->temp_min = value->temperature;
        p->temp_sum += value->temperature;
        p->temp_count++;
    }
    if (type == DC_SAMPLE_GASMIX && !p->has_gasmix) {
        p->gasmix = value->gasmix;
        p->has_gasmix = 1;
    }
    if (type == DC_SAMPLE_PRESSURE && isfinite(value->pressure.value) &&
        value->pressure.value > 0) {
        if (!p->has_pressure) {
            p->pressure_tank = value->pressure.tank;
            p->first_bar = value->pressure.value;
            p->has_pressure = 1;
        }
        if (value->pressure.tank == p->pressure_tank)
            p->last_bar = value->pressure.value;
    }
    if (type == DC_SAMPLE_DECO && value->deco.type == DC_DECO_DECOSTOP) p->deco = 1;
    if (type == DC_SAMPLE_LOCATION && !p->has_location) {
        p->location = value->location;
        p->has_location = 1;
    }
    if (p->invalid) return;
    if (type == DC_SAMPLE_TIME) {
        p->time = value->time;
        p->timed = 1;
    } else if (type == DC_SAMPLE_DEPTH && p->timed) {
        p->timed = 0;
        if (p->time > 86400000 || !(value->depth >= 0 && value->depth <= 500) ||
            (p->count && p->time <= p->last_time)) {
            p->invalid = 1;
            return;
        }
        p->last_time = p->time;
        p->last_depth = (unsigned int)(value->depth * 100 + 0.5);
        if (p->count == 512) {
            for (unsigned int i = 1; i < 256; ++i) {
                p->pairs[2*i] = p->pairs[4*i];
                p->pairs[2*i+1] = p->pairs[4*i+1];
            }
            p->count = 256;
            p->stride *= 2;
        }
        if (p->seen++ % p->stride) return;
        p->pairs[p->count * 2] = p->time;
        p->pairs[p->count * 2 + 1] = p->last_depth;
        p->count++;
    }
}

// The gas, tank, water, surface and position a scuba dive reports. Gas and
// tank only on open circuit: a rebreather's mixes are diluent and oxygen,
// not what the diver breathed. [out] arrives all NAN, from preview().
static void extras(dc_parser_t *parser, dc_divemode_t mode, const profile_t *p,
                   double *out) {
    if (mode == DC_DIVEMODE_OC) {
        unsigned int count = 0;
        if (dc_parser_get_field(parser, DC_FIELD_GASMIX_COUNT, 0, &count) ==
                DC_STATUS_SUCCESS && count) {
            dc_gasmix_t mix = {0};
            unsigned int index = p->has_gasmix && p->gasmix < count ? p->gasmix : 0;
            if (dc_parser_get_field(parser, DC_FIELD_GASMIX, index, &mix) ==
                    DC_STATUS_SUCCESS && mix.usage == DC_USAGE_NONE) {
                out[EXTRA_OXYGEN] = mix.oxygen;
                out[EXTRA_HELIUM] = mix.helium;
            }
        }
        count = 0;
        if (dc_parser_get_field(parser, DC_FIELD_TANK_COUNT, 0, &count) ==
            DC_STATUS_SUCCESS) {
            for (unsigned int i = 0; i < count; ++i) {
                dc_tank_t tank = {0};
                if (dc_parser_get_field(parser, DC_FIELD_TANK, i, &tank) !=
                        DC_STATUS_SUCCESS ||
                    tank.usage == DC_USAGE_OXYGEN || tank.usage == DC_USAGE_DILUENT)
                    continue;
                if (tank.beginpressure > 0) {
                    out[EXTRA_BEGIN_BAR] = tank.beginpressure;
                    out[EXTRA_END_BAR] = tank.endpressure;
                }
                if (tank.type != DC_TANKVOLUME_NONE && tank.volume > 0) {
                    out[EXTRA_VOLUME_L] = tank.volume;
                    out[EXTRA_WORK_BAR] = tank.workpressure;
                }
                break;
            }
        }
        if (isnan(out[EXTRA_BEGIN_BAR]) && p->has_pressure) {
            out[EXTRA_BEGIN_BAR] = p->first_bar;
            out[EXTRA_END_BAR] = p->last_bar;
        }
    }
    dc_salinity_t salinity = {0};
    if (dc_parser_get_field(parser, DC_FIELD_SALINITY, 0, &salinity) ==
        DC_STATUS_SUCCESS)
        out[EXTRA_SALT] = salinity.type == DC_WATER_SALT;
    double value = 0;
    if (dc_parser_get_field(parser, DC_FIELD_ATMOSPHERIC, 0, &value) ==
        DC_STATUS_SUCCESS)
        out[EXTRA_SURFACE_BAR] = value;
    value = 0;
    if (dc_parser_get_field(parser, DC_FIELD_TEMPERATURE_SURFACE, 0, &value) ==
        DC_STATUS_SUCCESS)
        out[EXTRA_AIR_C] = value;
    if (p->deco) out[EXTRA_DECO] = 1;
    if (p->has_location) {
        out[EXTRA_LATITUDE] = p->location.latitude;
        out[EXTRA_LONGITUDE] = p->location.longitude;
    }
}

static int preview(const unsigned char *data, unsigned int size,
                   const unsigned char *fingerprint, unsigned int length, void *user) {
    session_t *s = user;
    if (s->dives >= 2000) {
        s->parse_status = DC_STATUS_NOMEMORY;
        return 0;
    }
    dc_parser_t *parser = NULL;
    dc_datetime_t date = {.timezone = DC_TIMEZONE_NONE};
    unsigned int seconds = 0;
    dc_divemode_t mode = DC_DIVEMODE_OC;
    double depth = 0;
    profile_t profile = {.stride = 1};
    double water = NAN, coldest = NAN;
    double extra[EXTRA_COUNT];
    for (int i = 0; i < EXTRA_COUNT; ++i) extra[i] = NAN;
    dc_status_t rc = dc_parser_new(&parser, s->device, data, size);
    if (!rc) rc = dc_parser_get_datetime(parser, &date);
    if (!rc) rc = dc_parser_get_field(parser, DC_FIELD_DIVETIME, 0, &seconds);
    if (!rc) rc = dc_parser_get_field(parser, DC_FIELD_MAXDEPTH, 0, &depth);
    if (!rc) {
        dc_status_t field = dc_parser_get_field(parser, DC_FIELD_DIVEMODE, 0, &mode);
        // A driver with no mode to report leaves it as scuba. Gauge mode is
        // the one left out: a depth timer, not a dive the logbook describes.
        if (field != DC_STATUS_UNSUPPORTED && (field || mode == DC_DIVEMODE_GAUGE))
            rc = DC_STATUS_UNSUPPORTED;
    }
    if (!rc) {
        dc_status_t samples = dc_parser_samples_foreach(parser, sample, &profile);
        if (samples || profile.invalid || profile.count < 2) profile.count = 0;
    }
    if (profile.temp_count) {
        water = profile.temp_sum / profile.temp_count;
        coldest = profile.temp_min;
    } else if (!rc && parser) {
        // No sampled temperatures: the coldest the driver reports, if any.
        double minimum = 0;
        if (dc_parser_get_field(parser, DC_FIELD_TEMPERATURE_MINIMUM, 0, &minimum) ==
            DC_STATUS_SUCCESS)
            coldest = minimum;
    }
    if (!rc && parser) extras(parser, mode, &profile, extra);
    if (parser) dc_parser_destroy(parser);
    if (profile.count) {
        profile.pairs[profile.count * 2 - 2] = profile.last_time;
        profile.pairs[profile.count * 2 - 1] = profile.last_depth;
    }
    const int fields[] = {date.year, date.month, date.day, date.hour, date.minute,
                          date.second, date.timezone, rc,
                          mode == DC_DIVEMODE_FREEDIVE};
    s->summary(fields, seconds, depth, s->serial, fingerprint,
               fingerprint && length <= 128 ? length : 0, profile.pairs, profile.count,
               water, coldest, extra);
    ++s->dives;
    return !s->limit || s->dives < s->limit;
}

int sz_ble_preview(session_t *s, unsigned int family, unsigned int model,
                   unsigned int limit, write_callback_t send, summary_callback_t summary) {
    s->limit = limit;
    s->send = send;
    s->poll_reads = family == DC_FAMILY_SEAC_SCREEN;
    s->summary = summary;
    dc_custom_cbs_t callbacks = {
        .set_timeout = set_timeout, .read = read_packet, .write = write_packet,
        .poll = poll_input, .purge = purge, .sleep = delay, .ioctl = control,
    };
    dc_iterator_t *iterator = NULL;
    dc_descriptor_t *descriptor = NULL;
    dc_iostream_t *stream = NULL;
    dc_status_t rc = dc_descriptor_iterator_new(&iterator, NULL);
    if (rc) return rc;
    while ((rc = dc_iterator_next(iterator, &descriptor)) == DC_STATUS_SUCCESS) {
        if (dc_descriptor_get_type(descriptor) == family &&
            dc_descriptor_get_model(descriptor) == model &&
            (dc_descriptor_get_transports(descriptor) & DC_TRANSPORT_BLE)) break;
        dc_descriptor_free(descriptor);
        descriptor = NULL;
    }
    dc_iterator_free(iterator);
    if (rc) return rc == DC_STATUS_DONE ? DC_STATUS_NODEVICE : rc;
    rc = dc_custom_open(&stream, NULL, DC_TRANSPORT_BLE, &callbacks, s);
    if (!rc) rc = dc_device_open(&s->device, NULL, descriptor, stream);
    if (!rc) rc = dc_device_set_events(s->device, DC_EVENT_DEVINFO, device_info, s);
    if (!rc) rc = dc_device_foreach(s->device, preview, s);
    if (s->device) dc_device_close(s->device);
    if (stream) dc_iostream_close(stream);
    dc_descriptor_free(descriptor);
    return rc ? rc : s->parse_status;
}
