// SPDX-License-Identifier: GPL-2.0-only
/* Check used-ring dirty logging across device IOTLB mappings. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/if.h>
#include <linux/if_tun.h>
#include <linux/vhost.h>
#include <linux/virtio_config.h>
#include <linux/virtio_ring.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define PAGE_BYTES VHOST_PAGE_SIZE
#define RING_IOVA 0x10000000ULL
#define USED_IOVA 0x20000000ULL
#define CHECK(c) do { \
	if (!(c)) { \
		fprintf(stderr, "FAIL line %d: %s (errno=%d: %s)\n", \
			__LINE__, #c, errno, strerror(errno)); \
		exit(EXIT_FAILURE); \
	} \
} while (0)

static void *map_pages(size_t count)
{
	void *p = mmap(NULL, count * PAGE_BYTES, PROT_READ | PROT_WRITE,
		      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	CHECK(p != MAP_FAILED);
	return p;
}

static void map_iotlb(int fd, uint64_t iova, void *hva)
{
	struct vhost_msg_v2 msg = { .type = VHOST_IOTLB_MSG_V2 };

	msg.iotlb.iova = iova;
	msg.iotlb.size = PAGE_BYTES;
	msg.iotlb.uaddr = (uintptr_t)hva;
	msg.iotlb.perm = VHOST_ACCESS_RW;
	msg.iotlb.type = VHOST_IOTLB_UPDATE;
	CHECK(write(fd, &msg, sizeof(msg)) == sizeof(msg));
}

static bool dirty(unsigned char *bitmap, unsigned int page)
{
	return bitmap[page / 8] & (1U << (page % 8));
}

static void test_used_log(bool split)
{
	struct vhost_vring_state state = { .index = 1, .num = 8 };
	struct vhost_vring_addr addr = {
		.index = 1, .flags = 1U << VHOST_VRING_F_LOG,
		.log_guest_addr = 0x3000,
	};
	struct vhost_vring_file file = { .index = 1 };
	struct vhost_memory *mem;
	struct ifreq ifr = { .ifr_flags = IFF_TAP | IFF_NO_PI | IFF_VNET_HDR };
	struct pollfd pfd;
	struct vring_desc *desc;
	struct vring_avail *avail;
	unsigned char *ring = map_pages(1), *used = map_pages(3);
	unsigned char *bitmap = map_pages(1), *second = used + 2 * PAGE_BYTES;
	uint64_t features = (1ULL << VHOST_F_LOG_ALL) |
		(1ULL << VIRTIO_F_VERSION_1) |
		(1ULL << VIRTIO_F_ACCESS_PLATFORM);
	uint64_t log_base = (uintptr_t)bitmap, kick_value = 1;
	char *payload = (char *)ring + 1024;
	int fd, tap, kick, call, header_len = 10, rc;

	/* The used element starts on page 3 and ends on page 5. */
	if (split)
		memset(second, 0xff, 4);
	desc = (void *)ring;
	avail = (void *)(ring + 256);
	memset(payload, 0, 70);
	memset(payload + 10, 0xff, 6);
	memset(payload + 16, 0x02, 6);
	payload[22] = (char)0x88;
	payload[23] = (char)0xb5;
	desc[0].addr = RING_IOVA + 1024;
	desc[0].len = 70;
	avail->ring[0] = 0;
	avail->idx = 1;

	fd = open("/dev/vhost-net", O_RDWR);
	CHECK(fd >= 0);
	tap = open("/dev/net/tun", O_RDWR);
	CHECK(tap >= 0);
	strncpy(ifr.ifr_name, "vhost-log-tap", IFNAMSIZ - 1);
	CHECK(!ioctl(tap, TUNSETIFF, &ifr));
	CHECK(!ioctl(tap, TUNSETVNETHDRSZ, &header_len));
	kick = eventfd(0, 0);
	call = eventfd(0, EFD_NONBLOCK);
	CHECK(kick >= 0 && call >= 0);
	CHECK(!ioctl(fd, VHOST_SET_OWNER, NULL));
	mem = calloc(1, sizeof(*mem) + 3 * sizeof(mem->regions[0]));
	CHECK(mem);
	mem->nregions = 3;
	mem->regions[0] = (struct vhost_memory_region) {
		.guest_phys_addr = 0x1000, .memory_size = PAGE_BYTES,
		.userspace_addr = (uintptr_t)ring,
	};
	mem->regions[1] = (struct vhost_memory_region) {
		.guest_phys_addr = 0x3000, .memory_size = PAGE_BYTES,
		.userspace_addr = (uintptr_t)used,
	};
	mem->regions[2] = (struct vhost_memory_region) {
		.guest_phys_addr = 0x5000, .memory_size = PAGE_BYTES,
		.userspace_addr = (uintptr_t)second,
	};
	CHECK(!ioctl(fd, VHOST_SET_MEM_TABLE, mem));
	CHECK(!ioctl(fd, VHOST_SET_LOG_BASE, &log_base));
	CHECK(!ioctl(fd, VHOST_SET_FEATURES, &features));
	map_iotlb(fd, RING_IOVA, ring);
	map_iotlb(fd, USED_IOVA, used);
	map_iotlb(fd, USED_IOVA + PAGE_BYTES, second);
	CHECK(!ioctl(fd, VHOST_SET_VRING_NUM, &state));
	state.num = 0;
	CHECK(!ioctl(fd, VHOST_SET_VRING_BASE, &state));
	addr.desc_user_addr = RING_IOVA;
	addr.avail_user_addr = RING_IOVA + 256;
	addr.used_user_addr = USED_IOVA + (split ? PAGE_BYTES - 8 : 64);
	CHECK(!ioctl(fd, VHOST_SET_VRING_ADDR, &addr));
	file.fd = kick;
	CHECK(!ioctl(fd, VHOST_SET_VRING_KICK, &file));
	file.fd = call;
	CHECK(!ioctl(fd, VHOST_SET_VRING_CALL, &file));
	file.fd = tap;
	CHECK(!ioctl(fd, VHOST_NET_SET_BACKEND, &file));
	memset(bitmap, 0, PAGE_BYTES);
	CHECK(write(kick, &kick_value, sizeof(kick_value)) == sizeof(kick_value));
	pfd = (struct pollfd) { .fd = call, .events = POLLIN };
	rc = poll(&pfd, 1, 10000);
	CHECK(rc == 1 && (pfd.revents & POLLIN));
	CHECK(*(uint16_t *)(used + (split ? PAGE_BYTES - 6 : 66)) == 1);
	CHECK(!close(fd));
	printf("%s: first_page_dirty=%u second_page_dirty=%u second_segment=0x%08x\n",
	       split ? "split" : "single", dirty(bitmap, 3), dirty(bitmap, 5),
	       split ? *(uint32_t *)second : 0);
	CHECK(dirty(bitmap, 3));
	CHECK(dirty(bitmap, 5) == split);
	if (split)
		CHECK(*(uint32_t *)second != 0xffffffffU);
	CHECK(!close(tap));
	CHECK(!close(kick));
	CHECK(!close(call));
	CHECK(!munmap(ring, PAGE_BYTES));
	CHECK(!munmap(used, 3 * PAGE_BYTES));
	CHECK(!munmap(bitmap, PAGE_BYTES));
	free(mem);
}

int main(void)
{
	CHECK(sysconf(_SC_PAGESIZE) == PAGE_BYTES);
	test_used_log(false);
	test_used_log(true);
	puts("PASS used-ring IOTLB dirty logging");
	return 0;
}
