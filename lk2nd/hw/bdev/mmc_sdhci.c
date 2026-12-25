// SPDX-License-Identifier: BSD-3-Clause
/* Copyright (c) 2023 Nikita Travkin <nikita@trvn.ru> */
/*
 * Based on mmc_read() from mmc_wrapper.c.
 * Copyright (c) 2013-2015, The Linux Foundation
 */

#include <debug.h>
#include <crc32.h>
#include <err.h>
#include <lib/bio.h>
#include <lib/partition.h>
#include <mmc_sdhci.h>
#include <partition_parser.h>
#include <stdlib.h>
#include <string.h>
#include <target.h>

#include <lk2nd/device.h>
#include <lk2nd/util/container_of.h>

#include "bdev.h"

struct mmc_bdev {
	struct bdev dev;
	struct mmc_device *mmc;
};

static ssize_t lk2nd_mmc_sdhci_bdev_read_block(struct bdev *bdev, void *buf, bnum_t block, uint count)
{
	struct mmc_bdev *dev = container_of(bdev, struct mmc_bdev, dev);
	uint32_t block_size = dev->dev.block_size;
	uint32_t read_size = SDHCI_ADMA_MAX_TRANS_SZ;
	uint32_t data_len = count * block_size;
	uint64_t data_addr = (uint64_t)block * block_size;
	uint8_t *sptr = (uint8_t *)buf;
	uint32_t ret = 0;

	arch_clean_invalidate_cache_range((addr_t)(buf), data_len);

	while (data_len > read_size) {
		ret = mmc_sdhci_read(dev->mmc, (void *)sptr, (data_addr / block_size), (read_size / block_size));
		if (ret)
			return ERR_IO;

		sptr += read_size;
		data_addr += read_size;
		data_len -= read_size;
	}

	if (data_len) {
		ret = mmc_sdhci_read(dev->mmc, (void *)sptr, (data_addr / block_size), (data_len / block_size));
		if (ret)
			return ERR_IO;
	}

	return count * block_size;
}

/*
 * partition_publish() only understands MBR. The platform GPT parser uses
 * the boot device and its global partition table, so read the SD GPT via BIO.
 */
static int publish_sd_gpt(bdev_t *dev)
{
	static const uint8_t unused[PARTITION_TYPE_GUID_SIZE];
	STACKBUF_DMA_ALIGN(header, dev->block_size);
	uint64_t first, last, table;
	uint32_t size, crc, count, i;
	uint8_t *entries;
	int ret = 0;

	if (bio_read_block(dev, header, GPT_LBA, 1) != (ssize_t)dev->block_size)
		return ERR_IO;
	if (memcmp(header, "EFI PART", 8))
		return ERR_NOT_FOUND;

	size = GET_LONG(header + HEADER_SIZE_OFFSET);
	if (size < GPT_HEADER_SIZE || size > dev->block_size)
		return ERR_NOT_VALID;

	crc = GET_LONG(header + HEADER_CRC_OFFSET);
	PUT_LONG(header + HEADER_CRC_OFFSET, 0);
	if (~crc32(~0U, header, size) != crc ||
	    GET_LLWORD_FROM_BYTE(header + PRIMARY_HEADER_OFFSET) != GPT_LBA)
		return ERR_NOT_VALID;

	first = GET_LLWORD_FROM_BYTE(header + FIRST_USABLE_LBA_OFFSET);
	last = GET_LLWORD_FROM_BYTE(header + LAST_USABLE_LBA_OFFSET);
	table = GET_LLWORD_FROM_BYTE(header + PARTITION_ENTRIES_OFFSET);
	count = GET_LONG(header + PARTITION_COUNT_OFFSET);
	if (!count || count > NUM_PARTITIONS ||
	    GET_LONG(header + PENTRY_SIZE_OFFSET) != PARTITION_ENTRY_SIZE ||
	    first > last || last >= dev->block_count || table <= GPT_LBA || table >= first)
		return ERR_NOT_VALID;

	size = count * PARTITION_ENTRY_SIZE;
	if (size > (first - table) * dev->block_size)
		return ERR_NOT_VALID;

	entries = memalign(CACHE_LINE, ROUNDUP(size, CACHE_LINE));
	if (!entries)
		return ERR_NO_MEMORY;

	if (bio_read(dev, entries, table * dev->block_size, size) != (ssize_t)size) {
		ret = ERR_IO;
		goto out;
	}
	if (~crc32(~0U, entries, size) != GET_LONG(header + PARTITION_CRC_OFFSET)) {
		ret = ERR_NOT_VALID;
		goto out;
	}

	for (i = 0; i < count; i++) {
		uint8_t *entry = entries + i * PARTITION_ENTRY_SIZE;
		uint64_t start, end;
		char name[32];

		if (!memcmp(entry, unused, sizeof(unused)))
			continue;
		start = GET_LLWORD_FROM_BYTE(entry + FIRST_LBA_OFFSET);
		end = GET_LLWORD_FROM_BYTE(entry + LAST_LBA_OFFSET);
		if (start < first || end > last || end < start)
			continue;

		snprintf(name, sizeof(name), "%sp%u", dev->name, i + 1);
		ret = bio_publish_subdevice(dev->name, name, start, end - start + 1);
		if (ret < 0)
			break;
	}
out:
	free(entries);
	return ret;
}

void lk2nd_mmc_sdhci_bio_register(void)
{
	struct mmc_bdev *bdev = malloc(sizeof(*bdev));
	struct mmc_device *mmc;
	char name[32];
	int ret = ERR_NOT_FOUND;

	dprintf(INFO, "Registering mmc_sdhci bio devices...\n");
	mmc = target_get_sd_mmc();

	if (!mmc) {
		dprintf(INFO, "SD card MMC is unavailable.\n");
		free(bdev);
		return;
	}

	snprintf(name, sizeof(name), "mmc%d", mmc->config.slot);
	bio_initialize_bdev(&bdev->dev, name, mmc->card.block_size, mmc->card.capacity / mmc->card.block_size);

	bdev->mmc = mmc;
	bdev->dev.read_block = lk2nd_mmc_sdhci_bdev_read_block;

	bio_register_device(&bdev->dev);
	if (lk2nd_device_sd_gpt_enabled())
		ret = publish_sd_gpt(&bdev->dev);
	if (ret == ERR_NOT_FOUND)
		partition_publish(name, 0);
	else if (ret < 0)
		dprintf(CRITICAL, "%s: Failed to read GPT: %d\n", name, ret);
}
