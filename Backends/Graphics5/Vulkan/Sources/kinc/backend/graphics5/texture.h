#pragma once

#include "MiniVulkan.h"

struct texture_object {
	VkImage image;
	VkImageLayout imageLayout;

	VkDeviceMemory mem;
	VkImageView view;
	int32_t tex_width, tex_height;
};

typedef struct {
	struct texture_object texture;
	VkDeviceSize deviceSize;

	// Optimal-tiled textures: the CPU copy kinc_g5_texture_lock hands out,
	// uploaded by kinc_g5_texture_unlock (device-local memory can't be mapped).
	uint8_t *conversionBuffer;
	int stride;
	VkFormat format;
	// true: VK_IMAGE_TILING_OPTIMAL in device-local memory, filled by a copy.
	// false: VK_IMAGE_TILING_LINEAR in host-visible memory, mapped by lock.
	bool optimal;
} Texture5Impl;
