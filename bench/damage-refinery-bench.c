/*
 * Copyright (c) 2026 Andri Yngvason
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES WITH
 * REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY
 * AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY SPECIAL, DIRECT,
 * INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM
 * LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE
 * OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 */

#include "damage-refinery.h"
#include "frame.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <pthread.h>
#include <sched.h>
#include <getopt.h>
#include <time.h>
#include <inttypes.h>
#include <pixman.h>
#include <libdrm/drm_fourcc.h>

#define SYSFS_CPU "/sys/devices/system/cpu"

enum placement {
	PLACEMENT_SAME_CORE,
	PLACEMENT_SAME_LLC,
	PLACEMENT_OTHER_LLC,
};

struct handoff {
	pthread_mutex_t mutex;
	pthread_cond_t cond;
	struct nvnc_frame* frame;
	bool is_frame_ready;
	bool is_stopping;
};

static uint64_t gettime_us(clockid_t clock)
{
	struct timespec ts = { 0 };
	clock_gettime(clock, &ts);
	return ts.tv_sec * 1000000ULL + ts.tv_nsec / 1000ULL;
}

static uint32_t fourcc_from_pixel_size(int pixel_size)
{
	switch (pixel_size) {
	case 1: return DRM_FORMAT_RGB332;
	case 2: return DRM_FORMAT_RGB565;
	case 3: return DRM_FORMAT_RGB888;
	case 4: return DRM_FORMAT_XRGB8888;
	}
	return 0;
}

static void update_frame(struct nvnc_frame* frame, uint32_t value)
{
	uint8_t* pixels = frame->buffer->addr;
	size_t size = (size_t)frame->height * frame->stride *
		nvnc_frame_get_pixel_size(frame);

	for (size_t i = 0; i < size; ++i)
		pixels[i] = i + value;
}

static void* producer_run(void* userdata)
{
	struct handoff* handoff = userdata;

	for (uint32_t i = 0;; ++i) {
		pthread_mutex_lock(&handoff->mutex);
		while (handoff->is_frame_ready && !handoff->is_stopping)
			pthread_cond_wait(&handoff->cond, &handoff->mutex);
		bool is_stopping = handoff->is_stopping;
		pthread_mutex_unlock(&handoff->mutex);

		if (is_stopping)
			break;

		update_frame(handoff->frame, i);

		pthread_mutex_lock(&handoff->mutex);
		handoff->is_frame_ready = true;
		pthread_cond_signal(&handoff->cond);
		pthread_mutex_unlock(&handoff->mutex);
	}

	return NULL;
}

static void wait_for_frame(struct handoff* handoff)
{
	pthread_mutex_lock(&handoff->mutex);
	while (!handoff->is_frame_ready)
		pthread_cond_wait(&handoff->cond, &handoff->mutex);
	pthread_mutex_unlock(&handoff->mutex);
}

static void release_frame(struct handoff* handoff)
{
	pthread_mutex_lock(&handoff->mutex);
	handoff->is_frame_ready = false;
	pthread_cond_signal(&handoff->cond);
	pthread_mutex_unlock(&handoff->mutex);
}

static void stop_producer(struct handoff* handoff)
{
	pthread_mutex_lock(&handoff->mutex);
	handoff->is_stopping = true;
	pthread_cond_signal(&handoff->cond);
	pthread_mutex_unlock(&handoff->mutex);
}

static int start_producer(pthread_t* thread, struct handoff* handoff,
		int cpu)
{
	cpu_set_t cpus;
	CPU_ZERO(&cpus);
	CPU_SET(cpu, &cpus);

	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setaffinity_np(&attr, sizeof(cpus), &cpus);

	int rc = pthread_create(thread, &attr, producer_run, handoff);
	pthread_attr_destroy(&attr);

	if (rc != 0) {
		fprintf(stderr, "Failed to start producer on CPU %d: %s\n",
				cpu, strerror(rc));
		return -1;
	}

	return 0;
}

static int set_current_thread_cpu(int cpu)
{
	cpu_set_t cpus;
	CPU_ZERO(&cpus);
	CPU_SET(cpu, &cpus);

	int rc = pthread_setaffinity_np(pthread_self(), sizeof(cpus), &cpus);
	if (rc != 0) {
		fprintf(stderr, "Failed to set affinity to CPU %d: %s\n", cpu,
				strerror(rc));
		return -1;
	}

	return 0;
}

static int read_cpu_list(cpu_set_t* set, const char* path)
{
	FILE* file = fopen(path, "r");
	if (!file)
		return -1;

	CPU_ZERO(set);

	int first, last;
	while (fscanf(file, "%d", &first) == 1) {
		last = first;

		int c = fgetc(file);
		if (c == '-') {
			if (fscanf(file, "%d", &last) != 1)
				break;
			c = fgetc(file);
		}

		for (int i = first; i <= last; ++i)
			CPU_SET(i, set);

		if (c != ',')
			break;
	}

	fclose(file);
	return 0;
}

static int read_cache_level(int cpu, int index)
{
	char path[256];
	snprintf(path, sizeof(path), SYSFS_CPU "/cpu%d/cache/index%d/level",
			cpu, index);

	FILE* file = fopen(path, "r");
	if (!file)
		return -1;

	int level = -1;
	if (fscanf(file, "%d", &level) != 1)
		level = -1;

	fclose(file);
	return level;
}

static int read_llc_cpus(cpu_set_t* set, int cpu)
{
	int llc_index = -1;
	int llc_level = 0;

	for (int i = 0;; ++i) {
		int level = read_cache_level(cpu, i);
		if (level < 0)
			break;

		if (level > llc_level) {
			llc_level = level;
			llc_index = i;
		}
	}

	if (llc_index < 0)
		return -1;

	char path[256];
	snprintf(path, sizeof(path),
			SYSFS_CPU "/cpu%d/cache/index%d/shared_cpu_list",
			cpu, llc_index);
	return read_cpu_list(set, path);
}

static int read_core_cpus(cpu_set_t* set, int cpu)
{
	char path[256];
	snprintf(path, sizeof(path), SYSFS_CPU "/cpu%d/topology/core_cpus_list",
			cpu);
	return read_cpu_list(set, path);
}

static int find_first_cpu(const cpu_set_t* include, const cpu_set_t* exclude)
{
	for (int i = 0; i < CPU_SETSIZE; ++i)
		if (CPU_ISSET(i, include) && !CPU_ISSET(i, exclude))
			return i;
	return -1;
}

static int select_producer_cpu(enum placement placement, int consumer_cpu)
{
	cpu_set_t consumer, core, llc, online;

	CPU_ZERO(&consumer);
	CPU_SET(consumer_cpu, &consumer);

	if (read_core_cpus(&core, consumer_cpu) < 0 ||
			read_llc_cpus(&llc, consumer_cpu) < 0 ||
			read_cpu_list(&online, SYSFS_CPU "/online") < 0) {
		fprintf(stderr, "Failed to read CPU topology\n");
		return -1;
	}

	switch (placement) {
	case PLACEMENT_SAME_CORE:
		return find_first_cpu(&core, &consumer);
	case PLACEMENT_SAME_LLC:
		return find_first_cpu(&llc, &core);
	case PLACEMENT_OTHER_LLC:
		return find_first_cpu(&online, &llc);
	}

	return -1;
}

static int run_benchmark(int width, int height, uint32_t fourcc,
		uint64_t duration_us, enum placement placement)
{
	int consumer_cpu = 0;
	int producer_cpu = select_producer_cpu(placement, consumer_cpu);
	if (producer_cpu < 0) {
		fprintf(stderr, "No CPU matches the placement\n");
		return -1;
	}

	printf("Producer on CPU %d, consumer on CPU %d\n", producer_cpu,
			consumer_cpu);

	if (set_current_thread_cpu(consumer_cpu) < 0)
		return -1;

	struct nvnc_frame* frame = nvnc_frame_new(width, height, fourcc, 0);
	if (!frame) {
		fprintf(stderr, "Failed to allocate frame\n");
		return -1;
	}

	printf("Allocated frame at address %p with stride %"PRIi32"\n",
			frame->buffer->addr, frame->stride);

	struct damage_refinery refinery;
	if (damage_refinery_init(&refinery, width, height) < 0) {
		fprintf(stderr, "Failed to initialise damage refinery\n");
		nvnc_frame_unref(frame);
		return -1;
	}

	struct handoff handoff = {
		.mutex = PTHREAD_MUTEX_INITIALIZER,
		.cond = PTHREAD_COND_INITIALIZER,
		.frame = frame,
	};

	pthread_t producer;
	if (start_producer(&producer, &handoff, producer_cpu) < 0) {
		damage_refinery_destroy(&refinery);
		nvnc_frame_unref(frame);
		return -1;
	}

	struct pixman_region16 hint;
	pixman_region_init_rect(&hint, 0, 0, width, height);

	uint64_t start = gettime_us(CLOCK_MONOTONIC);
	uint64_t deadline = start + duration_us;
	uint64_t now;
	uint64_t refine_time = 0;
	int n_runs = 0;

	do {
		wait_for_frame(&handoff);

		uint64_t refine_start = gettime_us(CLOCK_MONOTONIC);

		struct pixman_region16 refined;
		pixman_region_init(&refined);
		damage_refine(&refinery, &refined, &hint, frame);
		pixman_region_fini(&refined);

		refine_time += gettime_us(CLOCK_MONOTONIC) - refine_start;

		release_frame(&handoff);

		n_runs++;
		now = gettime_us(CLOCK_MONOTONIC);
	} while (now < deadline);

	uint64_t dt = now - start;

	stop_producer(&handoff);
	pthread_join(producer, NULL);

	printf("Number of runs: %d\n", n_runs);
	printf("Took %"PRIu64" µs\n", dt);
	printf("Refining took %"PRIu64" µs\n", refine_time);
	printf("Runs per second: %.1f\n", n_runs * 1000000.0 / refine_time);

	pixman_region_fini(&hint);
	damage_refinery_destroy(&refinery);
	nvnc_frame_unref(frame);

	return 0;
}

static int usage(const char* self)
{
	fprintf(stderr, "Usage: %s [-d|--duration <seconds>] [-w|--width <pixels>] [-h|--height <pixels>] [-p|--pixel-size <1-4>] [-P|--placement <same-core|same-llc|other-llc>]\n",
			self);
	return 1;
}

static int parse_placement(enum placement* placement, const char* str)
{
	if (strcmp(str, "same-core") == 0)
		*placement = PLACEMENT_SAME_CORE;
	else if (strcmp(str, "same-llc") == 0)
		*placement = PLACEMENT_SAME_LLC;
	else if (strcmp(str, "other-llc") == 0)
		*placement = PLACEMENT_OTHER_LLC;
	else
		return -1;
	return 0;
}

int main(int argc, char* argv[])
{
	static const struct option long_options[] = {
		{ "duration", required_argument, NULL, 'd' },
		{ "width", required_argument, NULL, 'w' },
		{ "height", required_argument, NULL, 'h' },
		{ "pixel-size", required_argument, NULL, 'p' },
		{ "placement", required_argument, NULL, 'P' },
		{ NULL, 0, NULL, 0 },
	};

	uint64_t duration_us = 1000000;
	int width = 1920;
	int height = 1080;
	int pixel_size = 4;
	enum placement placement = PLACEMENT_SAME_LLC;

	int opt;
	while ((opt = getopt_long(argc, argv, "d:w:h:p:P:", long_options,
			NULL)) != -1) {
		switch (opt) {
		case 'd':
			duration_us = atof(optarg) * 1000000;
			break;
		case 'w':
			width = atoi(optarg);
			break;
		case 'h':
			height = atoi(optarg);
			break;
		case 'p':
			pixel_size = atoi(optarg);
			break;
		case 'P':
			if (parse_placement(&placement, optarg) < 0)
				return usage(argv[0]);
			break;
		default:
			return usage(argv[0]);
		}
	}

	uint32_t fourcc = fourcc_from_pixel_size(pixel_size);
	if (!fourcc) {
		fprintf(stderr, "Unsupported pixel size: %d\n", pixel_size);
		return usage(argv[0]);
	}

	return run_benchmark(width, height, fourcc, duration_us,
			placement) < 0 ? 1 : 0;
}
