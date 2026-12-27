/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

// Test images only, see .github/x270/f2fs/test-f2fs.sh
//
// f2fs_test_helper mapped <directory>
//	Uses a mapping of one file as the buffer for reads and writes of another
//	file on the same volume, while other threads write to it and sync it.
//	"mapped-a" and "mapped-b" must be there, and not be in the file cache.
// f2fs_test_helper attributes <file>
//	Removes each attribute as soon as the listing returned it.
// f2fs_test_helper fragment <directory>
//	Fills the volume with small files, and deletes every other one, so that
//	only single blocks are free. "make" writes a file into these; "full" fills
//	the rest and overwrites that file. "check" compares it. "split" writes to
//	a mapping with blocks and then holes on a full volume, so that the page
//	writer can only write a part of its requests.
// f2fs_test_helper truncate <directory>
//	"make" writes to files and sets odd sizes in several threads, while others
//	fsync() the same files. "check" compares them. "time" measures ftruncate().


#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <fs_attr.h>
#include <OS.h>

#include <syscalls.h>


static const size_t kFileSize = 16 * 1024 * 1024;
static const size_t kChunk = 1024 * 1024;

static volatile bool sStop = false;


static int
fail(const char* what)
{
	printf("  %s: %s\n", what, strerror(errno));
	return 1;
}


static void*
sync_thread(void* directory)
{
	char path[1024];
	snprintf(path, sizeof(path), "%s/mapped-noise", (const char*)directory);
	static char buffer[8192];
	int fd = open(path, O_RDWR | O_CREAT, 0644);
	for (int i = 0; !sStop; i++) {
		pwrite(fd, buffer, sizeof(buffer), (i % 200) * (off_t)sizeof(buffer));
		if (i % 4 == 0)
			fsync(fd);
		if (i % 16 == 0)
			sync();
	}
	close(fd);
	return NULL;
}


static int
test_mapped(const char* directory)
{
	if (chdir(directory) != 0)
		return fail("chdir");

	int a = open("mapped-a", O_RDONLY);
	int b = open("mapped-b", O_RDWR);
	int out = open("mapped-out", O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (a < 0 || b < 0 || out < 0)
		return fail("open");

	char* mapA = (char*)mmap(NULL, kFileSize, PROT_READ, MAP_SHARED, a, 0);
	char* mapB = (char*)mmap(NULL, kFileSize, PROT_READ | PROT_WRITE,
		MAP_SHARED, b, 0);
	if (mapA == MAP_FAILED || mapB == MAP_FAILED)
		return fail("mmap");

	pthread_t threads[2];
	for (int i = 0; i < 2; i++)
		pthread_create(&threads[i], NULL, &sync_thread, (void*)directory);

	int result = 0;
	for (size_t offset = 0; offset < kFileSize; offset += kChunk) {
		// the pages of mapA are read from the volume during the write
		if (pwrite(out, mapA + offset, kChunk, offset) != (ssize_t)kChunk) {
			result = fail("write from a mapping");
			break;
		}
	}
	for (size_t offset = 0; result == 0 && offset < kFileSize;
			offset += kChunk) {
		// and those of mapB during the read; the read starts in the middle of
		// a page
		size_t skip = offset == 0 ? 123 : 0;
		if (pread(out, mapB + offset + skip, kChunk - skip, offset + skip)
				!= (ssize_t)(kChunk - skip)) {
			result = fail("read into a mapping");
		}
	}

	sStop = true;
	for (int i = 0; i < 2; i++)
		pthread_join(threads[i], NULL);
	if (result == 0 && memcmp(mapA + 123, mapB + 123, kFileSize - 123) != 0) {
		printf("  the contents differ\n");
		result = 1;
	}
	if (msync(mapB, kFileSize, MS_SYNC) != 0)
		result = fail("msync");
	return result;
}


static int
test_attributes(const char* path)
{
	int fd = open(path, O_RDWR);
	if (fd < 0)
		return fail("open");

	int attrDir = _kern_open_attr_dir(fd, NULL, false);
	if (attrDir < 0) {
		errno = attrDir;
		return fail("open attribute directory");
	}

	int removed = 0;
	while (true) {
		char buffer[sizeof(struct dirent) + 256];
		struct dirent* entry = (struct dirent*)buffer;
		ssize_t count = _kern_read_dir(attrDir, entry, sizeof(buffer), 1);
		if (count == 0)
			break;
		if (count < 0) {
			errno = count;
			return fail("read attribute directory");
		}
		if (fs_remove_attr(fd, entry->d_name) != 0)
			return fail(entry->d_name);
		removed++;
	}
	printf("  removed %d attributes\n", removed);

	_kern_rewind_dir(attrDir);
	char buffer[sizeof(struct dirent) + 256];
	if (_kern_read_dir(attrDir, (struct dirent*)buffer, sizeof(buffer), 1)
			!= 0) {
		printf("  attributes left: %s\n", ((struct dirent*)buffer)->d_name);
		return 1;
	}
	return 0;
}


static const int kPieces = 512;


static void
fill_pattern(uint32* buffer, int piece, uint32 seed)
{
	for (int i = 0; i < 1024; i++)
		buffer[i] = (piece * 1024 + i) * 2654435761u ^ seed;
}


/*!	Writes, or compares, the file "fragmented" in one go. */
static int
pattern_file(const char* how, int flags, uint32 seed)
{
	const size_t size = kPieces * 4096;
	uint8* expected = (uint8*)malloc(size);
	uint8* found = (uint8*)malloc(size);
	for (int i = 0; i < kPieces; i++)
		fill_pattern((uint32*)(expected + i * 4096), i, seed);

	int fd = open("fragmented", flags, 0644);
	if (fd < 0)
		return fail(how);
	int result = 0;
	if ((flags & O_ACCMODE) == O_RDONLY) {
		if (read(fd, found, size) != (ssize_t)size)
			result = fail(how);
		else if (memcmp(expected, found, size) != 0) {
			printf("  %s: the contents differ\n", how);
			result = 1;
		}
	} else if (write(fd, expected, size) != (ssize_t)size || fsync(fd) != 0)
		result = fail(how);
	close(fd);
	free(expected);
	free(found);
	return result;
}


static int
test_fragment(const char* mode, const char* directory)
{
	if (chdir(directory) != 0)
		return fail("chdir");
	if (strcmp(mode, "check1") == 0)
		return pattern_file("check", O_RDONLY, 1);
	if (strcmp(mode, "check2") == 0)
		return pattern_file("check", O_RDONLY, 2);

	static char block[4096];
	char name[64];
	if (strcmp(mode, "make") == 0) {
		int count = 0;
		for (;; count++) {
			snprintf(name, sizeof(name), "small-%d", count);
			int fd = open(name, O_WRONLY | O_CREAT | O_TRUNC, 0644);
			if (fd < 0)
				break;
			memset(block, count, sizeof(block));
			ssize_t written = write(fd, block, sizeof(block));
			close(fd);
			if (written != (ssize_t)sizeof(block))
				break;
		}
		sync();
		for (int i = 0; i < count; i += 2) {
			snprintf(name, sizeof(name), "small-%d", i);
			if (unlink(name) != 0)
				return fail(name);
		}
		sync();
		sync();
		printf("  %d small files\n", count);
		return pattern_file("write into the holes",
			O_WRONLY | O_CREAT | O_TRUNC, 1);
	}

	const size_t size = kPieces * 4096;
	int sparse = -1;
	if (strcmp(mode, "split") == 0) {
		sparse = open("fragmented", O_RDWR);
		// not at a limit of the page writer's requests
		if (sparse < 0 || ftruncate(sparse, size / 2 + 37 * 4096) != 0
			|| ftruncate(sparse, size) != 0 || fsync(sparse) != 0)
			return fail("make a sparse file");
	}

	int fd = open("filler", O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		return fail("filler");
	while (write(fd, block, sizeof(block)) > 0)
		;
	if (errno != ENOSPC)
		return fail("fill the volume");
	close(fd);
	sync();
	if (sparse < 0)
		return pattern_file("overwrite on a full volume", O_WRONLY, 2);

	uint8* map = (uint8*)mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED,
		sparse, 0);
	if (map == MAP_FAILED)
		return fail("mmap");
	for (int i = 0; i < kPieces; i++)
		fill_pattern((uint32*)(map + i * 4096), i, 1);
	printf("  msync() on the full volume: %s\n",
		msync(map, size, MS_SYNC) == 0 ? "ok" : strerror(errno));
	sync();
	// the rest of the pages can be written when there is room
	if (unlink("filler") != 0)
		return fail("delete the filler");
	sync();
	if (msync(map, size, MS_SYNC) != 0 || fsync(sparse) != 0)
		return fail("msync() with room");
	munmap(map, size);
	close(sparse);
	return 0;
}


static const int kThreads = 4;
static const int kFiles = 50;
static const int kRounds = 8;
static const int kMaxSize = 40000;

struct truncate_thread {
	int				number;
	bool			check;
	int				bad;
	volatile int	fd;
	volatile bool	stop;
};


/*!	Does the same random changes to a file and to a buffer. For a check, only
	to the buffer, and then compares the file with that.
*/
static void*
truncate_thread_main(void* data)
{
	truncate_thread* self = (truncate_thread*)data;
	uint8* model = (uint8*)malloc(kMaxSize);
	uint8* found = (uint8*)malloc(kMaxSize + 1);

	for (int file = 0; file < kFiles; file++) {
		unsigned int seed = self->number * 1000 + file + 1;
		char name[64];
		snprintf(name, sizeof(name), "truncate-%d-%d", self->number, file);
		int fd = open(name, self->check ? O_RDONLY
			: O_RDWR | O_CREAT | O_TRUNC, 0644);
		if (fd < 0) {
			self->bad++;
			fail(name);
			continue;
		}
		self->fd = fd;

		int size = 0;
		memset(model, 0, kMaxSize);
		for (int round = 0; round < kRounds; round++) {
			int start = rand_r(&seed) % (size + 1);
			int length = 1 + rand_r(&seed) % 12000;
			if (start + length > kMaxSize)
				length = kMaxSize - start;
			for (int i = 0; i < length; i++)
				model[start + i] = 1 + rand_r(&seed) % 255;
			if (start + length > size)
				size = start + length;
			if (!self->check
				&& pwrite(fd, model + start, length, start) != length) {
				self->bad++;
				fail("write");
			}

			// mostly to somewhere in what was just written, sometimes larger
			int newSize = start + rand_r(&seed) % (length + 1);
			if (rand_r(&seed) % 4 == 0)
				newSize = rand_r(&seed) % kMaxSize;
			if (newSize < size)
				memset(model + newSize, 0, size - newSize);
			size = newSize;
			if (!self->check && ftruncate(fd, size) != 0) {
				self->bad++;
				fail("ftruncate");
			}
			if (!self->check)
				usleep(10000);
		}

		if (self->check) {
			ssize_t bytes = pread(fd, found, kMaxSize + 1, 0);
			if (bytes != size) {
				printf("  %s: size %d instead of %d\n", name, (int)bytes,
					size);
				self->bad++;
			} else if (memcmp(model, found, size) != 0) {
				int first = 0;
				while (model[first] == found[first])
					first++;
				printf("  %s: differs from %d on, size %d\n", name, first,
					size);
				self->bad++;
			}
			self->fd = -1;
			close(fd);
		}
		// else leaves it open: the other thread may still use it
	}
	self->stop = true;
	free(model);
	free(found);
	return NULL;
}


static void*
fsync_thread_main(void* data)
{
	truncate_thread* thread = (truncate_thread*)data;
	while (!thread->stop) {
		if (thread->fd < 0)
			usleep(100);
		else if (fsync(thread->fd) != 0) {
			thread->bad++;
			fail("fsync");
			break;
		}
	}
	return NULL;
}


static void*
noise_thread_main(void* _stop)
{
	static char buffer[1024 * 1024];
	int fd = open("truncate-noise", O_RDWR | O_CREAT, 0644);
	for (int i = 0; !*(volatile bool*)_stop; i++) {
		pwrite(fd, buffer, sizeof(buffer), (i % 8) * (off_t)sizeof(buffer));
		if (i % 8 == 7)
			fsync(fd);
	}
	close(fd);
	unlink("truncate-noise");
	return NULL;
}


static int
time_truncate(const char* what, int size)
{
	const int kCount = 50;
	static char buffer[8192];
	memset(buffer, 'x', sizeof(buffer));
	int fd = open("truncate-time", O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0 || pwrite(fd, buffer, sizeof(buffer), 0) != sizeof(buffer)
		|| fsync(fd) != 0)
		return fail("truncate-time");

	bigtime_t total = 0;
	bigtime_t longest = 0;
	for (int i = 0; i < kCount; i++) {
		bigtime_t start = system_time();
		if (ftruncate(fd, size) != 0)
			return fail("ftruncate");
		bigtime_t time = system_time() - start;
		total += time;
		if (time > longest)
			longest = time;
		if (ftruncate(fd, sizeof(buffer)) != 0)
			return fail("ftruncate");
	}
	close(fd);
	unlink("truncate-time");
	printf("  %d times ftruncate() to %s: %.1f us each, at most %d us\n",
		kCount, what, (double)total / kCount, (int)longest);
	return 0;
}


static int
test_truncate(const char* mode, const char* directory)
{
	if (chdir(directory) != 0)
		return fail("chdir");

	if (strcmp(mode, "time") == 0) {
		if (time_truncate("the end of a block", 4096) != 0
			|| time_truncate("the middle of a block", 5000) != 0)
			return 1;
		volatile bool stop = false;
		pthread_t noise;
		pthread_create(&noise, NULL, &noise_thread_main, (void*)&stop);
		int result = time_truncate("the end of a block, with a writer", 4096);
		if (result == 0) {
			result = time_truncate("the middle of a block, with a writer",
				5000);
		}
		stop = true;
		pthread_join(noise, NULL);
		return result;
	}

	const bool check = strcmp(mode, "check") == 0;
	truncate_thread threads[kThreads];
	pthread_t ids[kThreads];
	pthread_t syncIDs[kThreads];
	int bad = 0;
	for (int i = 0; i < kThreads; i++) {
		threads[i].number = i;
		threads[i].check = check;
		threads[i].bad = 0;
		threads[i].fd = -1;
		threads[i].stop = false;
		pthread_create(&ids[i], NULL, &truncate_thread_main, &threads[i]);
		if (!check)
			pthread_create(&syncIDs[i], NULL, &fsync_thread_main, &threads[i]);
	}
	for (int i = 0; i < kThreads; i++) {
		pthread_join(ids[i], NULL);
		if (!check)
			pthread_join(syncIDs[i], NULL);
		bad += threads[i].bad;
	}
	if (check)
		printf("  %d of %d files are wrong\n", bad, kThreads * kFiles);
	return bad == 0 ? 0 : 1;
}


int
main(int argc, char** argv)
{
	if (argc == 4 && strcmp(argv[1], "truncate") == 0)
		return test_truncate(argv[2], argv[3]);
	if (argc == 4 && strcmp(argv[1], "fragment") == 0)
		return test_fragment(argv[2], argv[3]);
	if (argc == 3 && strcmp(argv[1], "mapped") == 0)
		return test_mapped(argv[2]);
	if (argc == 3 && strcmp(argv[1], "attributes") == 0)
		return test_attributes(argv[2]);
	return 2;
}
