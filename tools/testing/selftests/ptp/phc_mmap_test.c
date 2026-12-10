// SPDX-License-Identifier: GPL-2.0
/*
 * PHC shared-memory mmap test.
 *
 * Maps the phc_mmap_abi page exposed by a PTP hardware clock and reads the PHC
 * time without a system call, interpolating via the CPU counter.  Verifies the
 * read time is non-zero and monotonic non-decreasing.
 *
 * Usage: phc_mmap_test <device> [count]
 *   <device>  e.g. /dev/ptp_mmap0
 */
#include <errno.h>
#include <endian.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <linux/phc_mmap.h>

#define NSEC_PER_SEC 1000000000ULL

/*
 * Read the system counter used for interpolation.  The counter to read is
 * determined by the architecture: cntvct_el0 on arm64, the TSC on x86_64.
 */
static inline uint64_t read_counter(void)
{
#ifdef __aarch64__
	uint64_t v;

	asm volatile("mrs %0, cntvct_el0" : "=r"(v));
	return v;
#elif defined(__x86_64__)
	uint32_t lo, hi;

	asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
	return ((uint64_t)hi << 32) | lo;
#else
	return 0;
#endif
}

/*
 * Read the PHC time (ns) from the shared phc_mmap_abi page, interpolating the
 * stale counter/time pair up to "now" using the system counter.
 */
static uint64_t read_phc_ns(struct phc_mmap_abi *abi)
{
	uint32_t seq0, seq1;
	uint64_t counter_value, time_sec, time_frac_sec;
	uint64_t period_frac, sec_hi, frac_lo, nsec;
	uint8_t period_shift;
	uint64_t delta, cur_counter;
	unsigned __int128 pfx;

	do {
		seq0 = __atomic_load_n(&abi->seq_count, __ATOMIC_ACQUIRE) & ~1u;
		counter_value = le64toh(__atomic_load_n(&abi->counter_value,
						       __ATOMIC_RELAXED));
		time_sec = le64toh(__atomic_load_n(&abi->time_sec,
						   __ATOMIC_RELAXED));
		time_frac_sec = le64toh(__atomic_load_n(&abi->time_frac_sec,
							__ATOMIC_RELAXED));
		period_frac = le64toh(__atomic_load_n(&abi->counter_period_frac_sec,
						      __ATOMIC_RELAXED));
		period_shift = __atomic_load_n(&abi->counter_period_shift,
					       __ATOMIC_RELAXED);
		seq1 = __atomic_load_n(&abi->seq_count, __ATOMIC_ACQUIRE);
	} while (seq0 != seq1);

	cur_counter = read_counter();
	delta = (cur_counter >= counter_value) ?
		cur_counter - counter_value : 0;

	/*
	 * Interpolate: seconds since the snapshot = delta * period_frac >> shift,
	 * held as a 128-bit fixed point (high 64 bits = seconds, low 64 bits =
	 * fraction of a second in units of 1/2^64).
	 */
	pfx = (unsigned __int128)delta * period_frac;
	pfx >>= period_shift;
	pfx += time_frac_sec;
	sec_hi = pfx >> 64;
	frac_lo = (uint64_t)pfx;
	nsec = (uint64_t)(((unsigned __int128)frac_lo * NSEC_PER_SEC) >> 64);

	return (time_sec + sec_hi) * NSEC_PER_SEC + nsec;
}

int main(int argc, char **argv)
{
	struct phc_mmap_abi *abi;
	const char *dev;
	long count = 1000;
	long i;
	uint64_t prev, cur;
	int fd;
	int violations = 0, zero_reads = 0;

	if (argc < 2) {
		fprintf(stderr, "Usage: %s <device> [count]\n", argv[0]);
		return 1;
	}
	dev = argv[1];
	if (argc >= 3)
		count = strtol(argv[2], NULL, 10);
	if (count <= 0)
		count = 1000;

	fd = open(dev, O_RDONLY);
	if (fd < 0) {
		perror("open");
		return 1;
	}

	abi = mmap(NULL, getpagesize(), PROT_READ, MAP_SHARED, fd, 0);
	if (abi == MAP_FAILED) {
		perror("mmap");
		close(fd);
		return 1;
	}

	prev = read_phc_ns(abi);
	for (i = 0; i < count; i++) {
		cur = read_phc_ns(abi);
		if (cur == 0)
			zero_reads++;
		if (cur < prev)
			violations++;
		prev = cur;
	}

	printf("device    : %s\n", dev);
	printf("samples   : %ld\n", count);
	printf("last      : %" PRIu64 " ns\n", prev);
	printf("zero reads: %d\n", zero_reads);
	printf("violations: %d\n", violations);

	munmap(abi, getpagesize());
	close(fd);

	return (zero_reads || violations) ? 1 : 0;
}
