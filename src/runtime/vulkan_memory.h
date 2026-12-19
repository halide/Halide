#ifndef HALIDE_RUNTIME_VULKAN_MEMORY_H
#define HALIDE_RUNTIME_VULKAN_MEMORY_H

#include "internal/block_allocator.h"
#include "internal/memory_resources.h"
#include "vulkan_internal.h"

// Uncomment to enable verbose memory allocation debugging
// #define HL_VK_DEBUG_MEM 1

namespace Halide {
namespace Runtime {
namespace Internal {
namespace Vulkan {

// --------------------------------------------------------------------------

// Enable external client to override Vulkan allocation callbacks (if they so desire)
WEAK ScopedSpinLock::AtomicFlag custom_allocation_callbacks_lock = 0;
WEAK const VkAllocationCallbacks *custom_allocation_callbacks = nullptr;  // nullptr => use Vulkan runtime implementation

struct VulkanDeviceMemoryBlock {
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void *mapped_ptr = nullptr;
};

struct VulkanAllocation {
    VkBuffer buffer = VK_NULL_HANDLE;
    uint64_t size = 0;
    void *host_ptr = nullptr;
    void *alloc_handle = nullptr;
};

// Runtime wrapper stored in halide_buffer_t::device to track a buffer allocation,
// its owning halide_vulkan_memory_allocator, reference count across crops, and element offset.
struct VulkanBufferRegion {
    VulkanAllocation allocation = {};
    halide_vulkan_memory_allocator *allocator = nullptr;
    VulkanBufferRegion *owner = nullptr;
    int32_t indexing_offset = 0;
    uint32_t ref_count = 0;
};

HALIDE_ALWAYS_INLINE VkBuffer vk_uint64_to_buffer(uint64_t handle) {
#if (VK_USE_64_BIT_PTR_DEFINES == 1)
    return reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(handle));
#else
    return static_cast<VkBuffer>(handle);
#endif
}

HALIDE_ALWAYS_INLINE uint64_t vk_buffer_to_uint64(VkBuffer buffer) {
#if (VK_USE_64_BIT_PTR_DEFINES == 1)
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(buffer));
#else
    return static_cast<uint64_t>(buffer);
#endif
}

// --------------------------------------------------------------------------

// Runtime configuration parameters to adjust the behaviour of the block allocator
struct VulkanMemoryConfig {
    size_t maximum_pool_size = 0;          //< Maximum number of bytes to allocate for the entire pool (including all blocks). Specified in bytes. Zero means no constraint
    size_t minimum_block_size = 4 * 1024;  //< Default block size is 4KB
    size_t maximum_block_size = 0;         //< Specified in bytes. Zero means no constraint
    size_t maximum_block_count = 0;        //< Maximum number of blocks to allocate. Zero means no constraint
    size_t nearest_multiple = 32;          //< Always round up the requested region sizes to the given integer value. Zero means no constraint
};
WEAK VulkanMemoryConfig memory_allocator_config;

// --------------------------------------------------------------------------

/** Vulkan Memory Allocator class interface for managing large
 * memory requests stored as contiguous blocks of memory, which
 * are then sub-allocated into smaller regions of
 * memory to avoid the excessive cost of vkAllocate and the limited
 * number of available allocation calls through the API.
 */
class VulkanMemoryAllocator {
public:
    // disable copy constructors and assignment
    VulkanMemoryAllocator(const VulkanMemoryAllocator &) = delete;
    VulkanMemoryAllocator &operator=(const VulkanMemoryAllocator &) = delete;

    // disable non-factory construction
    VulkanMemoryAllocator() = delete;
    ~VulkanMemoryAllocator() = delete;

    // Factory methods for creation / destruction
    static VulkanMemoryAllocator *create(void *user_context, const VulkanMemoryConfig &config,
                                         VkDevice dev, VkPhysicalDevice phys_dev,
                                         const SystemMemoryAllocatorFns &system_allocator,
                                         const VkAllocationCallbacks *alloc_callbacks = nullptr);

    static int destroy(void *user_context, VulkanMemoryAllocator *allocator);

    // Public interface methods
    MemoryRegion *reserve(void *user_context, const MemoryRequest &request);
    int conform(void *user_context, MemoryRequest *request);  //< conforms the given memory request into one that can be allocated
    int release(void *user_context, MemoryRegion *region);    //< unmark and cache the region for reuse
    int reclaim(void *user_context, MemoryRegion *region);    //< free the region and consolidate
    int retain(void *user_context, MemoryRegion *region);     //< retain the region and increase its use count
    bool collect(void *user_context);                         //< returns true if any blocks were removed
    int destroy(void *user_context);

    void *map(void *user_context, MemoryRegion *region);
    int unmap(void *user_context, MemoryRegion *region);
    MemoryRegion *create_crop(void *user_context, MemoryRegion *region, const RegionIndexing &indexing);
    int destroy_crop(void *user_context, MemoryRegion *region);
    MemoryRegion *owner_of(void *user_context, MemoryRegion *region);

    VkDevice current_device() const {
        return this->device;
    }
    VkPhysicalDevice current_physical_device() const {
        return this->physical_device;
    }
    VkPhysicalDeviceLimits current_physical_device_limits() const {
        return this->physical_device_limits;
    }
    const VkAllocationCallbacks *callbacks() const {
        return this->alloc_callbacks;
    }

    static const VulkanMemoryConfig &default_config();

    static int allocate_block(void *instance_ptr, MemoryBlock *block);
    static int deallocate_block(void *instance_ptr, MemoryBlock *block);
    static int conform_block_request(void *instance_ptr, MemoryRequest *request);

    static int allocate_region(void *instance_ptr, MemoryRegion *region);
    static int deallocate_region(void *instance_ptr, MemoryRegion *region);
    static int conform_region_request(void *instance_ptr, MemoryRequest *request);

    size_t bytes_allocated_for_blocks() const;
    size_t blocks_allocated() const;

    size_t bytes_allocated_for_regions() const;
    size_t regions_allocated() const;

private:
    static constexpr uint32_t invalid_memory_heap = uint32_t(-1);
    static constexpr uint32_t invalid_usage_flags = uint32_t(-1);
    static constexpr uint32_t invalid_memory_type = uint32_t(VK_MAX_MEMORY_TYPES);

    // Initializes a new instance
    int initialize(void *user_context, const VulkanMemoryConfig &config,
                   VkDevice dev, VkPhysicalDevice phys_dev,
                   const SystemMemoryAllocatorFns &system_allocator,
                   const VkAllocationCallbacks *alloc_callbacks = nullptr);

    uint32_t select_memory_usage(void *user_context, MemoryProperties properties) const;

    uint32_t preferred_flags_for_memory_properties(void *user_context, MemoryProperties properties) const;
    uint32_t required_flags_for_memory_properties(void *user_context, MemoryProperties properties) const;

    bool is_valid_memory_type_for_heap(void *user_context,
                                       VkPhysicalDeviceMemoryProperties *memory_properties,
                                       uint32_t memory_type_index,
                                       uint32_t heap_index) const;

    bool is_preferred_memory_type_for_flags(void *user_context,
                                            VkPhysicalDeviceMemoryProperties *memory_properties,
                                            uint32_t memory_type_index,
                                            uint32_t preferred_flags,
                                            uint32_t required_flags) const;

    bool is_valid_memory_type_for_flags(void *user_context,
                                        VkPhysicalDeviceMemoryProperties *memory_properties,
                                        uint32_t memory_type_index,
                                        uint32_t required_flags) const;

    int lookup_requirements(void *user_context, size_t size, uint32_t usage_flags, VkMemoryRequirements *memory_requirements);

    size_t block_byte_count = 0;
    size_t block_count = 0;
    size_t region_byte_count = 0;
    size_t region_count = 0;
    void *owner_context = nullptr;
    VulkanMemoryConfig config;
    VkDevice device = nullptr;
    VkPhysicalDevice physical_device = nullptr;
    VkPhysicalDeviceLimits physical_device_limits = {};
    const VkAllocationCallbacks *alloc_callbacks = nullptr;
    BlockAllocator *block_allocator = nullptr;
};

VulkanMemoryAllocator *VulkanMemoryAllocator::create(void *user_context,
                                                     const VulkanMemoryConfig &cfg, VkDevice dev, VkPhysicalDevice phys_dev,
                                                     const SystemMemoryAllocatorFns &system_allocator,
                                                     const VkAllocationCallbacks *alloc_callbacks) {

    if (system_allocator.allocate == nullptr) {
        error(user_context) << "VulkanBlockAllocator: Unable to create instance! Missing system allocator interface!\n";
        return nullptr;
    }

    VulkanMemoryAllocator *result = reinterpret_cast<VulkanMemoryAllocator *>(
        system_allocator.allocate(user_context, sizeof(VulkanMemoryAllocator)));

    if (result == nullptr) {
        error(user_context) << "VulkanMemoryAllocator: Failed to create instance! Out of memory!\n";
        return nullptr;  // caller must handle error case for out-of-memory
    }

    result->initialize(user_context, cfg, dev, phys_dev, system_allocator, alloc_callbacks);
    return result;
}

int VulkanMemoryAllocator::destroy(void *user_context, VulkanMemoryAllocator *instance) {
    if (instance == nullptr) {
        error(user_context) << "VulkanBlockAllocator: Unable to destroy instance! Invalid instance pointer!\n";
        return halide_error_code_internal_error;
    }
    BlockAllocator::MemoryAllocators allocators = instance->block_allocator->current_allocators();
    instance->destroy(user_context);
    if (allocators.system.deallocate == nullptr) {
        error(user_context) << "VulkanBlockAllocator: Unable to destroy instance! Missing system allocator interface!\n";
        return halide_error_code_internal_error;
    }
    allocators.system.deallocate(user_context, instance);
    return halide_error_code_success;
}

int VulkanMemoryAllocator::initialize(void *user_context,
                                      const VulkanMemoryConfig &cfg, VkDevice dev, VkPhysicalDevice phys_dev,
                                      const SystemMemoryAllocatorFns &system_allocator,
                                      const VkAllocationCallbacks *callbacks) {

    owner_context = user_context;
    config = cfg;
    device = dev;
    physical_device = phys_dev;
    alloc_callbacks = callbacks;
    region_count = 0;
    region_byte_count = 0;
    block_count = 0;
    block_byte_count = 0;
    BlockAllocator::MemoryAllocators allocators;
    allocators.system = system_allocator;
    allocators.block = {VulkanMemoryAllocator::allocate_block, VulkanMemoryAllocator::deallocate_block, VulkanMemoryAllocator::conform_block_request};
    allocators.region = {VulkanMemoryAllocator::allocate_region, VulkanMemoryAllocator::deallocate_region, VulkanMemoryAllocator::conform_region_request};
    BlockAllocator::Config block_allocator_config = {0};
    block_allocator_config.maximum_pool_size = cfg.maximum_pool_size;
    block_allocator_config.maximum_block_count = cfg.maximum_block_count;
    block_allocator_config.maximum_block_size = cfg.maximum_block_size;
    block_allocator_config.minimum_block_size = cfg.minimum_block_size;
    block_allocator_config.nearest_multiple = cfg.nearest_multiple;
    block_allocator = BlockAllocator::create(user_context, block_allocator_config, allocators);
    if (block_allocator == nullptr) {
        error(user_context) << "VulkanMemoryAllocator: Failed to create BlockAllocator! Out of memory?!\n";
        return halide_error_code_out_of_memory;
    }

    // get the physical device properties to determine limits and allocation requirements
    VkPhysicalDeviceProperties physical_device_properties = {0};
    memset(&physical_device_limits, 0, sizeof(VkPhysicalDeviceLimits));
    vkGetPhysicalDeviceProperties(physical_device, &physical_device_properties);
    memcpy(&physical_device_limits, &(physical_device_properties.limits), sizeof(VkPhysicalDeviceLimits));
    return halide_error_code_success;
}

MemoryRegion *VulkanMemoryAllocator::reserve(void *user_context, const MemoryRequest &request) {
#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Reserving memory ("
                   << "user_context=" << user_context << " "
                   << "block_allocator=" << (void *)(block_allocator) << " "
                   << "request_size=" << (uint32_t)(request.size) << " "
                   << "device=" << (void *)(device) << " "
                   << "physical_device=" << (void *)(physical_device) << ") ...\n";
#endif

    if ((device == nullptr) || (physical_device == nullptr)) {
        error(user_context) << "VulkanMemoryAllocator: Unable to reserve memory! Invalid device handle!\n";
        return nullptr;
    }

    if (block_allocator == nullptr) {
        error(user_context) << "VulkanMemoryAllocator: Unable to reserve memory! Invalid block allocator!\n";
        return nullptr;
    }

    return block_allocator->reserve(this, request);
}

void *VulkanMemoryAllocator::map(void *user_context, MemoryRegion *region) {
#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Mapping region ("
                   << "user_context=" << user_context << " "
                   << "device=" << (void *)(device) << " "
                   << "physical_device=" << (void *)(physical_device) << " "
                   << "region=" << (void *)(region) << " "
                   << "region_size=" << (uint32_t)region->allocation.size << " "
                   << "region_offset=" << (uint32_t)region->allocation.offset << ") ...\n";
#endif
    if ((device == nullptr) || (physical_device == nullptr)) {
        error(user_context) << "VulkanMemoryAllocator: Unable to map memory! Invalid device handle!\n";
        return nullptr;
    }

    if (block_allocator == nullptr) {
        error(user_context) << "VulkanMemoryAllocator: Unable to map memory! Invalid block allocator!\n";
        return nullptr;
    }

    MemoryRegion *owner = owner_of(user_context, region);
    RegionAllocator *region_allocator = RegionAllocator::find_allocator(user_context, owner);
    if (region_allocator == nullptr) {
        error(user_context) << "VulkanMemoryAllocator: Unable to map region! Invalid region allocator handle!\n";
        return nullptr;  // NOTE: caller must handle nullptr
    }

    BlockResource *block_resource = region_allocator->block_resource();
    if (block_resource == nullptr) {
        error(user_context) << "VulkanMemoryAllocator: Unable to map region! Invalid block resource handle!\n";
        return nullptr;  // NOTE: caller must handle nullptr
    }

    VulkanDeviceMemoryBlock *mem_block = reinterpret_cast<VulkanDeviceMemoryBlock *>(block_resource->memory.handle);
    if ((mem_block == nullptr) || (mem_block->mapped_ptr == nullptr)) {
        error(user_context) << "VulkanMemoryAllocator: Unable to map region! Block is not host-mapped!\n";
        return nullptr;  // NOTE: caller must handle nullptr
    }

    return offset_address(mem_block->mapped_ptr, region->allocation.offset);
}

int VulkanMemoryAllocator::unmap(void *user_context, MemoryRegion *region) {
    // Host-visible blocks remain persistently mapped until deallocate_block.
    return halide_error_code_success;
}

MemoryRegion *VulkanMemoryAllocator::create_crop(void *user_context, MemoryRegion *region, const RegionIndexing &indexing) {
#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Cropping region ("
                   << "user_context=" << user_context << " "
                   << "device=" << (void *)(device) << " "
                   << "physical_device=" << (void *)(physical_device) << " "
                   << "region=" << (void *)(region) << " "
                   << "region_size=" << (uint32_t)region->allocation.size << " "
                   << "region_offset=" << (uint32_t)region->allocation.offset << " "
                   << "indexing_offset=" << (int32_t)indexing.offset << ") ...\n";
#endif
    if ((device == nullptr) || (physical_device == nullptr)) {
        error(user_context) << "VulkanMemoryAllocator: Unable to crop region! Invalid device handle!\n";
        return nullptr;
    }

    MemoryRegion *owner = owner_of(user_context, region);
    RegionAllocator *region_allocator = RegionAllocator::find_allocator(user_context, owner);
    if (region_allocator == nullptr) {
        error(user_context) << "VulkanMemoryAllocator: Unable to unmap region! Invalid region allocator handle!\n";
        return nullptr;  // NOTE: caller must handle nullptr
    }

    // increment usage count
    int error_code = region_allocator->retain(this, owner);
    if (error_code != halide_error_code_success) {
        error(user_context) << "VulkanMemoryAllocator: Unable to crop region! Failed to retain memory region!\n";
        return nullptr;  // NOTE: caller must handle nullptr
    }

    // create a new region to return, and copy all the other region's properties
    const BlockAllocator::MemoryAllocators &allocators = block_allocator->current_allocators();
    if (allocators.system.allocate == nullptr) {
        error(user_context) << "VulkanMemoryAllocator: Unable to create crop! Missing system allocator interface!\n";
        return nullptr;
    }

    MemoryRegion *memory_region = reinterpret_cast<MemoryRegion *>(
        allocators.system.allocate(user_context, sizeof(MemoryRegion)));

    if (memory_region == nullptr) {
        error(user_context) << "VulkanMemoryAllocator: Failed to allocate memory region! Out of memory!\n";
        return nullptr;
    }
    memcpy(memory_region, owner, sizeof(MemoryRegion));

    // point the handle to the owner of the allocated region, and update the indexing offset
    memory_region->is_owner = false;
    memory_region->handle = (void *)owner;
    memory_region->indexing.offset += owner->indexing.offset + indexing.offset;
    return memory_region;
}

int VulkanMemoryAllocator::destroy_crop(void *user_context, MemoryRegion *region) {
    if (region == nullptr) {
        error(user_context) << "VulkanMemoryAllocator: Failed to destroy crop! Invalid memory region!\n";
        return halide_error_code_generic_error;
    }

    MemoryRegion *owner = owner_of(user_context, region);
    RegionAllocator *region_allocator = RegionAllocator::find_allocator(user_context, owner);
    if (region_allocator == nullptr) {
        error(user_context) << "VulkanMemoryAllocator: Unable to destroy crop region! Invalid region allocator handle!\n";
        return halide_error_code_internal_error;
    }

    // decrement usage count
    int error_code = region_allocator->release(this, owner);
    if (error_code != halide_error_code_success) {
        error(user_context) << "VulkanBlockAllocator: Unable to destroy crop region! Region allocator failed to release memory region!\n";
        return error_code;
    }

    // discard the copied region struct
    const BlockAllocator::MemoryAllocators &allocators = block_allocator->current_allocators();
    if (allocators.system.deallocate == nullptr) {
        error(user_context) << "VulkanBlockAllocator: Unable to destroy crop region! Missing system allocator interface!\n";
        return halide_error_code_internal_error;
    }
    allocators.system.deallocate(user_context, region);
    return halide_error_code_success;
}

MemoryRegion *VulkanMemoryAllocator::owner_of(void *user_context, MemoryRegion *region) {
    if (region->is_owner) {
        return region;
    } else {
        // If this is a cropped region, use the handle to retrieve the owner of the allocation
        return reinterpret_cast<MemoryRegion *>(region->handle);
    }
}

int VulkanMemoryAllocator::release(void *user_context, MemoryRegion *region) {
#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Releasing region ("
                   << "user_context=" << user_context << " "
                   << "region=" << (void *)(region) << " "
                   << "size=" << (uint32_t)region->allocation.size << " "
                   << "offset=" << (uint32_t)region->allocation.offset << ") ...\n";
#endif
    if ((device == nullptr) || (physical_device == nullptr)) {
        error(user_context) << "VulkanMemoryAllocator: Unable to release region! Invalid device handle!\n";
        return halide_error_code_generic_error;
    }
    if (block_allocator == nullptr) {
        error(user_context) << "VulkanMemoryAllocator: Unable to release region! Invalid block allocator!\n";
        return halide_error_code_generic_error;
    }
    return block_allocator->release(this, region);
}

int VulkanMemoryAllocator::reclaim(void *user_context, MemoryRegion *region) {
#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Reclaiming region ("
                   << "user_context=" << user_context << " "
                   << "region=" << (void *)(region) << " "
                   << "size=" << (uint32_t)region->allocation.size << " "
                   << "offset=" << (uint32_t)region->allocation.offset << ") ...\n";
#endif
    if ((device == nullptr) || (physical_device == nullptr)) {
        error(user_context) << "VulkanMemoryAllocator: Unable to reclaim region! Invalid device handle!\n";
        return halide_error_code_generic_error;
    }
    if (block_allocator == nullptr) {
        error(user_context) << "VulkanMemoryAllocator: Unable to reclaim region! Invalid block allocator!\n";
        return halide_error_code_generic_error;
    }
    return block_allocator->reclaim(this, region);
}

int VulkanMemoryAllocator::retain(void *user_context, MemoryRegion *region) {
#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Retaining region ("
                   << "user_context=" << user_context << " "
                   << "region=" << (void *)(region) << " "
                   << "size=" << (uint32_t)region->allocation.size << " "
                   << "offset=" << (uint32_t)region->allocation.offset << ") ...\n";
#endif
    if ((device == nullptr) || (physical_device == nullptr)) {
        error(user_context) << "VulkanMemoryAllocator: Unable to retain region! Invalid device handle!\n";
        return halide_error_code_generic_error;
    }
    if (block_allocator == nullptr) {
        error(user_context) << "VulkanMemoryAllocator: Unable to retain region! Invalid block allocator!\n";
        return halide_error_code_generic_error;
    }
    return block_allocator->retain(this, region);
}

bool VulkanMemoryAllocator::collect(void *user_context) {
#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Collecting unused memory ("
                   << "user_context=" << user_context << ") ... \n";
#endif
    if ((device == nullptr) || (physical_device == nullptr) || (block_allocator == nullptr)) {
        return false;
    }
    return block_allocator->collect(this);
}

int VulkanMemoryAllocator::destroy(void *user_context) {
#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Destroying allocator ("
                   << "user_context=" << user_context << ") ... \n";
#endif
    if (block_allocator != nullptr) {
        BlockAllocator::destroy(user_context, block_allocator);
        block_allocator = nullptr;
    }
    region_count = 0;
    region_byte_count = 0;
    block_count = 0;
    block_byte_count = 0;
    return halide_error_code_success;
}

const VulkanMemoryConfig &
VulkanMemoryAllocator::default_config() {
    static VulkanMemoryConfig result;
    return result;
}

// --
int VulkanMemoryAllocator::lookup_requirements(void *user_context, size_t size, uint32_t usage_flags, VkMemoryRequirements *memory_requirements) {
#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Looking up requirements ("
                   << "user_context=" << user_context << " "
                   << "size=" << (uint32_t)size << ", "
                   << "usage_flags=" << usage_flags << ") ... \n";
#endif
    VkBufferCreateInfo create_info = {
        VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,  // struct type
        nullptr,                               // struct extending this
        0,                                     // create flags
        size,                                  // buffer size (in bytes)
        usage_flags,                           // buffer usage flags
        VK_SHARING_MODE_EXCLUSIVE,             // sharing mode
        0, nullptr};

    // Create a buffer to determine alignment requirements
    VkBuffer buffer = VK_NULL_HANDLE;
    VkResult result = vkCreateBuffer(this->device, &create_info, this->alloc_callbacks, &buffer);
    if (result != VK_SUCCESS) {
#if defined(HL_VK_DEBUG_MEM)
        debug(nullptr) << "VulkanMemoryAllocator: Failed to create buffer to find requirements!\n\t"
                       << "vkCreateBuffer returned: " << vk_get_error_name(result) << "\n";
#endif
        error(user_context) << "VulkanRegionAllocator: Failed to create buffer to gather memory requirements!\n";
        return halide_error_code_device_malloc_failed;
    }

    vkGetBufferMemoryRequirements(this->device, buffer, memory_requirements);
    vkDestroyBuffer(this->device, buffer, this->alloc_callbacks);
    return halide_error_code_success;
}

int VulkanMemoryAllocator::conform_block_request(void *instance_ptr, MemoryRequest *request) {

    VulkanMemoryAllocator *instance = reinterpret_cast<VulkanMemoryAllocator *>(instance_ptr);
    if (instance == nullptr) {
        return halide_error_code_success;
    }

    void *user_context = instance->owner_context;
#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Conforming block request ("
                   << "user_context=" << user_context << " "
                   << "request=" << (void *)(request) << ") ... \n";
#endif

    if ((instance->device == nullptr) || (instance->physical_device == nullptr)) {
        error(user_context) << "VulkanRegionAllocator: Unable to conform block request! Invalid device handle!\n";
        return halide_error_code_internal_error;
    }

    VkMemoryRequirements memory_requirements = {0};
    uint32_t usage_flags = instance->select_memory_usage(user_context, request->properties);
    int error_code = instance->lookup_requirements(user_context, request->size, usage_flags, &memory_requirements);
    if (error_code != halide_error_code_success) {
        error(user_context) << "VulkanRegionAllocator: Failed to conform block request! Unable to lookup requirements!\n";
        return error_code;
    }

#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Block allocated ("
                   << "size=" << (uint32_t)request->size << ", "
                   << "required_alignment=" << (uint32_t)memory_requirements.alignment << ", "
                   << "required_size=" << (uint32_t)memory_requirements.size << ", "
                   << "uniform_buffer_offset_alignment=" << (uint32_t)instance->physical_device_limits.minUniformBufferOffsetAlignment << ", "
                   << "storage_buffer_offset_alignment=" << (uint32_t)instance->physical_device_limits.minStorageBufferOffsetAlignment << ", "
                   << "dedicated=" << (request->dedicated ? "true" : "false") << ")\n";

    const MemoryRequest original_request = *request;
#endif

    request->properties.alignment = memory_requirements.alignment;
    conform_memory_request(request, memory_requirements.size, memory_requirements.alignment, instance->config.nearest_multiple);

#if defined(HL_VK_DEBUG_MEM)
    if ((request->size != original_request.size) || (request->alignment != original_request.alignment) || (request->offset != original_request.offset)) {
        debug(nullptr) << "VulkanMemoryAllocator: Adjusting request to match requirements (\n"
                       << "  size = " << (uint64_t)original_request.size << " => " << (uint64_t)request->size << ",\n"
                       << "  alignment = " << (uint64_t)original_request.alignment << " => " << (uint64_t)request->alignment << ",\n"
                       << "  offset = " << (uint64_t)original_request.offset << " => " << (uint64_t)request->offset << ",\n"
                       << "  required.size = " << (uint64_t)memory_requirements.size << ",\n"
                       << "  required.alignment = " << (uint64_t)memory_requirements.alignment << "\n)\n";
    }
#endif

    return halide_error_code_success;
}

int VulkanMemoryAllocator::allocate_block(void *instance_ptr, MemoryBlock *block) {
    VulkanMemoryAllocator *instance = reinterpret_cast<VulkanMemoryAllocator *>(instance_ptr);
    if (instance == nullptr) {
        return halide_error_code_success;
    }

    void *user_context = instance->owner_context;
    if ((instance->device == nullptr) || (instance->physical_device == nullptr)) {
        error(user_context) << "VulkanBlockAllocator: Unable to allocate block! Invalid device handle!\n";
        return halide_error_code_internal_error;
    }

    if (block == nullptr) {
        error(user_context) << "VulkanBlockAllocator: Unable to allocate block! Invalid pointer!\n";
        return halide_error_code_internal_error;
    }

#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Allocating block ("
                   << "user_context=" << user_context << " "
                   << "block=" << (void *)(block) << " "
                   << "size=" << (uint64_t)block->size << ", "
                   << "dedicated=" << (block->dedicated ? "true" : "false") << " "
                   << "usage=" << halide_memory_usage_name(block->properties.usage) << " "
                   << "caching=" << halide_memory_caching_name(block->properties.caching) << " "
                   << "visibility=" << halide_memory_visibility_name(block->properties.visibility) << ")\n";
#endif

    VulkanDeviceMemoryBlock *mem_block = (VulkanDeviceMemoryBlock *)vk_host_malloc(
        nullptr, sizeof(VulkanDeviceMemoryBlock), 0, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT, instance->alloc_callbacks);
    if (mem_block == nullptr) {
        error(user_context) << "VulkanBlockAllocator: Unable to allocate block! Failed to allocate device memory handle!\n";
        return halide_error_code_out_of_memory;
    }
    memset(mem_block, 0, sizeof(VulkanDeviceMemoryBlock));

    VkPhysicalDeviceMemoryProperties memory_properties;
    vkGetPhysicalDeviceMemoryProperties(instance->physical_device, &memory_properties);

    // Attempt to allocate device memory with the requested flags, trying each type until successful
    uint32_t selected_type = invalid_memory_type;
    uint32_t preferred_flags = instance->preferred_flags_for_memory_properties(user_context, block->properties);
    uint32_t required_flags = instance->required_flags_for_memory_properties(user_context, block->properties);

    // Try preferred flags first
    for (uint32_t type_index = 0; type_index < memory_properties.memoryTypeCount; type_index++) {
        if (!instance->is_preferred_memory_type_for_flags(user_context, &memory_properties, type_index, preferred_flags, required_flags)) {
            continue;
        }

        // Allocate memory
        VkMemoryAllocateInfo alloc_info = {
            VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,  // struct type
            nullptr,                                 // struct extending this
            block->size,                             // size of allocation in bytes
            type_index                               // memory type index from physical device
        };

        VkResult result = vkAllocateMemory(instance->device, &alloc_info, instance->alloc_callbacks, &mem_block->memory);
        if (result == VK_SUCCESS) {
            selected_type = type_index;
            break;
        }

#if defined(HL_VK_DEBUG_MEM)
        debug(user_context) << "VulkanMemoryAllocator: Allocation request for preferred flags was not successful (\n"
                            << "\tblock=" << (void *)(block) << "\n"
                            << "\ttype_index=" << type_index << "\n"
                            << "\tsize=" << (uint64_t)block->size << "\n"
                            << "\tdedicated=" << (block->dedicated ? "true" : "false") << "\n"
                            << "\tusage=" << halide_memory_usage_name(block->properties.usage) << "\n"
                            << "\tcaching=" << halide_memory_caching_name(block->properties.caching) << "\n"
                            << "\tvisibility=" << halide_memory_visibility_name(block->properties.visibility) << "\n"
                            << "\tblocks_allocated=" << (uint64_t)instance->blocks_allocated() << "\n"
                            << "\tbytes_allocated_for_blocks=" << (uint64_t)instance->bytes_allocated_for_blocks() << "\n"
                            << "\tregions_allocated=" << (uint64_t)instance->regions_allocated() << "\n"
                            << "\tbytes_allocated_for_regions=" << (uint64_t)instance->bytes_allocated_for_regions() << "\n)\n"
                            << "vkAllocateMemory returned: "
                            << vk_get_error_name(result) << "\n";
#endif
    }

    // try any valid type on any valid pool
    if (selected_type == invalid_memory_type) {
        for (uint32_t type_index = 0; type_index < memory_properties.memoryTypeCount; type_index++) {
            if (!instance->is_valid_memory_type_for_flags(user_context, &memory_properties, type_index, required_flags)) {
                continue;
            }

            // Allocate memory
            VkMemoryAllocateInfo alloc_info = {
                VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,  // struct type
                nullptr,                                 // struct extending this
                block->size,                             // size of allocation in bytes
                type_index                               // memory type index from physical device
            };

            VkResult result = vkAllocateMemory(instance->device, &alloc_info, instance->alloc_callbacks, &mem_block->memory);
            if (result == VK_SUCCESS) {
                selected_type = type_index;
                break;
            }
#if defined(HL_VK_DEBUG_MEM)
            debug(user_context) << "VulkanMemoryAllocator: Allocation request for valid flags was not successful (\n"
                                << "\tblock=" << (void *)(block) << "\n"
                                << "\ttype_index=" << type_index << "\n"
                                << "\tsize=" << (uint64_t)block->size << "\n"
                                << "\tdedicated=" << (block->dedicated ? "true" : "false") << "\n"
                                << "\tusage=" << halide_memory_usage_name(block->properties.usage) << "\n"
                                << "\tcaching=" << halide_memory_caching_name(block->properties.caching) << "\n"
                                << "\tvisibility=" << halide_memory_visibility_name(block->properties.visibility) << "\n"
                                << "\tblocks_allocated=" << (uint64_t)instance->blocks_allocated() << "\n"
                                << "\tbytes_allocated_for_blocks=" << (uint64_t)instance->bytes_allocated_for_blocks() << "\n"
                                << "\tregions_allocated=" << (uint64_t)instance->regions_allocated() << "\n"
                                << "\tbytes_allocated_for_regions=" << (uint64_t)instance->bytes_allocated_for_regions() << "\n)\n"
                                << "vkAllocateMemory returned: "
                                << vk_get_error_name(result) << "\n";
#endif
        }
    }

    if (selected_type == invalid_memory_type) {
        vk_host_free(nullptr, mem_block, instance->alloc_callbacks);
        mem_block = nullptr;
        error(user_context) << "VulkanMemoryAllocator: Allocation failed for block (\n"
                            << "\tblock=" << (void *)(block) << "\n"
                            << "\tsize=" << (uint64_t)block->size << "\n"
                            << "\tdedicated=" << (block->dedicated ? "true" : "false") << "\n"
                            << "\tusage=" << halide_memory_usage_name(block->properties.usage) << "\n"
                            << "\tcaching=" << halide_memory_caching_name(block->properties.caching) << "\n"
                            << "\tvisibility=" << halide_memory_visibility_name(block->properties.visibility) << "\n"
                            << "\tblocks_allocated=" << (uint64_t)instance->blocks_allocated() << "\n"
                            << "\tbytes_allocated_for_blocks=" << (uint64_t)instance->bytes_allocated_for_blocks() << "\n"
                            << "\tregions_allocated=" << (uint64_t)instance->regions_allocated() << "\n"
                            << "\tbytes_allocated_for_regions=" << (uint64_t)instance->bytes_allocated_for_regions() << "\n)\n";
        return halide_error_code_device_malloc_failed;
    }

    // Persistently map host-visible blocks once so sub-allocated regions can share
    // the block concurrently without conflicting vkMapMemory/vkUnmapMemory calls.
    if (required_flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
        VkResult map_res = vkMapMemory(instance->device, mem_block->memory, 0, block->size, 0, &mem_block->mapped_ptr);
        if (map_res != VK_SUCCESS) {
            vkFreeMemory(instance->device, mem_block->memory, instance->alloc_callbacks);
            vk_host_free(nullptr, mem_block, instance->alloc_callbacks);
            error(user_context) << "VulkanMemoryAllocator: Persistent vkMapMemory failed with " << vk_get_error_name(map_res) << "\n";
            return halide_error_code_device_malloc_failed;
        }
    }

#ifdef DEBUG_RUNTIME
    debug(nullptr) << "vkAllocateMemory: Allocated memory for device region (" << (uint64_t)block->size << " bytes) ...\n";
#endif

    block->handle = (void *)mem_block;
    instance->block_byte_count += block->size;
    instance->block_count++;
    return halide_error_code_success;
}

int VulkanMemoryAllocator::deallocate_block(void *instance_ptr, MemoryBlock *block) {
    VulkanMemoryAllocator *instance = reinterpret_cast<VulkanMemoryAllocator *>(instance_ptr);
    if (instance == nullptr) {
        return halide_error_code_success;
    }

    void *user_context = instance->owner_context;
#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Deallocating block ("
                   << "user_context=" << user_context << " "
                   << "block=" << (void *)(block) << ") ... \n";
#endif

    if ((instance->device == nullptr) || (instance->physical_device == nullptr)) {
        error(user_context) << "VulkanBlockAllocator: Unable to deallocate block! Invalid device handle!\n";
        return halide_error_code_internal_error;
    }

    if (block == nullptr) {
        error(user_context) << "VulkanBlockAllocator: Unable to deallocate block! Invalid pointer!\n";
        return halide_error_code_internal_error;
    }

#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanBlockAllocator: deallocating block ("
                   << "size=" << (uint32_t)block->size << ", "
                   << "dedicated=" << (block->dedicated ? "true" : "false") << " "
                   << "usage=" << halide_memory_usage_name(block->properties.usage) << " "
                   << "caching=" << halide_memory_caching_name(block->properties.caching) << " "
                   << "visibility=" << halide_memory_visibility_name(block->properties.visibility) << ")\n";
#endif

    // Nothing to do if device memory was already freed
    if (block->handle == nullptr) {
        return halide_error_code_success;
    }

    VulkanDeviceMemoryBlock *mem_block = reinterpret_cast<VulkanDeviceMemoryBlock *>(block->handle);
    if (mem_block == nullptr) {
        error(user_context) << "VulkanBlockAllocator: Unable to deallocate block! Invalid device memory handle!\n";
        return halide_error_code_internal_error;
    }

    if (mem_block->mapped_ptr != nullptr) {
        vkUnmapMemory(instance->device, mem_block->memory);
        mem_block->mapped_ptr = nullptr;
    }
    vkFreeMemory(instance->device, mem_block->memory, instance->alloc_callbacks);
#ifdef DEBUG_RUNTIME
    debug(nullptr) << "vkFreeMemory: Deallocated memory for device region (" << (uint64_t)block->size << " bytes) ...\n";
#endif

    if (instance->block_count > 0) {
        instance->block_count--;
    } else {
        error(nullptr) << "VulkanRegionAllocator: Block counter invalid ... resetting to zero!\n";
        instance->block_count = 0;
    }

    if (int64_t(instance->block_byte_count) - int64_t(block->size) >= 0) {
        instance->block_byte_count -= block->size;
    } else {
        error(nullptr) << "VulkanRegionAllocator: Block byte counter invalid ... resetting to zero!\n";
        instance->block_byte_count = 0;
    }

    block->handle = nullptr;
    vk_host_free(nullptr, mem_block, instance->alloc_callbacks);
    mem_block = nullptr;
    return halide_error_code_success;
}

size_t VulkanMemoryAllocator::blocks_allocated() const {
    return block_count;
}

size_t VulkanMemoryAllocator::bytes_allocated_for_blocks() const {
    return block_byte_count;
}

uint32_t VulkanMemoryAllocator::required_flags_for_memory_properties(
    void *user_context, MemoryProperties properties) const {

    uint32_t required_flags = 0;  //< must have in order to enable requested access
    switch (properties.visibility) {
    case MemoryVisibility::DeviceOnly:
        required_flags |= VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        break;
    case MemoryVisibility::DeviceToHost:
        required_flags |= VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        break;
    case MemoryVisibility::HostToDevice:
        required_flags |= VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        break;
    case MemoryVisibility::DefaultVisibility:
    case MemoryVisibility::HostOnly:
        break;
    case MemoryVisibility::InvalidVisibility:
        error(user_context) << "VulkanMemoryAllocator: Unable to convert type! Invalid memory visibility request!\n\t"
                            << "caching=" << halide_memory_caching_name(properties.caching) << "\n";
        return invalid_memory_type;
    };

    // The runtime never flushes or invalidates mapped ranges, so a coherent request
    // must get coherent memory, also from the fallback that only uses the required
    // flags. Every device has a HOST_VISIBLE | HOST_COHERENT memory type (Vulkan spec).
    switch (properties.caching) {
    case MemoryCaching::CachedCoherent:
    case MemoryCaching::UncachedCoherent:
        if (required_flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
            required_flags |= VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        }
        break;
    case MemoryCaching::Cached:
    case MemoryCaching::Uncached:
    case MemoryCaching::DefaultCaching:
        break;
    case MemoryCaching::InvalidCaching:
    default:
        error(user_context) << "VulkanMemoryAllocator: Unable to convert type! Invalid memory caching request!\n\t"
                            << "caching=" << halide_memory_caching_name(properties.caching) << "\n";
        return invalid_memory_type;
    };
    return required_flags;
}

uint32_t VulkanMemoryAllocator::preferred_flags_for_memory_properties(
    void *user_context, MemoryProperties properties) const {

    uint32_t preferred_flags = 0;  //< preferred memory flags for requested access type
    switch (properties.visibility) {
    case MemoryVisibility::HostOnly:
        preferred_flags |= VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        break;
    case MemoryVisibility::DeviceToHost:
        // The host reads this memory, so by default prefer it cached: device-local
        // host-visible memory (e.g. a resizable BAR window into VRAM) is uncached for
        // the CPU, and reads from it crawl across the bus (~20 MB/s instead of ~10 GB/s).
        // An explicit caching request decides by itself (below).
        if (properties.caching == MemoryCaching::DefaultCaching) {
            preferred_flags |= VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        }
        break;
    case MemoryVisibility::HostToDevice:
    case MemoryVisibility::DefaultVisibility:
    case MemoryVisibility::DeviceOnly:
        break;
    case MemoryVisibility::InvalidVisibility:
        error(user_context) << "VulkanMemoryAllocator: Unable to convert type! Invalid memory visibility request!\n\t"
                            << "caching=" << halide_memory_caching_name(properties.caching) << "\n";
        return invalid_memory_type;
    };

    uint32_t required_flags = required_flags_for_memory_properties(user_context, properties);
    switch (properties.caching) {
    case MemoryCaching::CachedCoherent:
        if (required_flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
            preferred_flags |= VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        }
        break;
    case MemoryCaching::UncachedCoherent:
        if (required_flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
            preferred_flags |= VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        }
        break;
    case MemoryCaching::Cached:
        if (required_flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
            preferred_flags |= VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        }
        break;
    case MemoryCaching::Uncached:
    case MemoryCaching::DefaultCaching:
        break;
    case MemoryCaching::InvalidCaching:
    default:
        error(user_context) << "VulkanMemoryAllocator: Unable to convert type! Invalid memory caching request!\n\t"
                            << "caching=" << halide_memory_caching_name(properties.caching) << "\n";
        return invalid_memory_type;
    };
    return preferred_flags;
}

bool VulkanMemoryAllocator::is_valid_memory_type_for_heap(void *user_context,
                                                          VkPhysicalDeviceMemoryProperties *memory_properties,
                                                          uint32_t memory_type_index,
                                                          uint32_t heap_index) const {

    if (memory_type_index < memory_properties->memoryTypeCount) {
        if (memory_properties->memoryTypes[memory_type_index].heapIndex == heap_index) {
            return true;
        }
    }
    return false;
}

bool VulkanMemoryAllocator::is_valid_memory_type_for_flags(void *user_context,
                                                           VkPhysicalDeviceMemoryProperties *memory_properties,
                                                           uint32_t memory_type_index,
                                                           uint32_t required_flags) const {

    if (memory_type_index < memory_properties->memoryTypeCount) {
        const VkMemoryPropertyFlags property_flags = memory_properties->memoryTypes[memory_type_index].propertyFlags;
        if (required_flags) {
            if ((property_flags & required_flags) != required_flags) {
                return false;
            }
        }
        return true;
    }
    return false;
}

bool VulkanMemoryAllocator::is_preferred_memory_type_for_flags(void *user_context,
                                                               VkPhysicalDeviceMemoryProperties *memory_properties,
                                                               uint32_t memory_type_index,
                                                               uint32_t preferred_flags,
                                                               uint32_t required_flags) const {

    if (memory_type_index < memory_properties->memoryTypeCount) {
        const VkMemoryPropertyFlags property_flags = memory_properties->memoryTypes[memory_type_index].propertyFlags;
        if (required_flags) {
            if ((property_flags & required_flags) != required_flags) {
                return false;
            }
        }

        if (preferred_flags) {
            if ((property_flags & preferred_flags) != preferred_flags) {
                return false;
            }
        }
        return true;
    }
    return false;
}

// --

int VulkanMemoryAllocator::conform(void *user_context, MemoryRequest *request) {

    // NOTE: Vulkan will only allow us to bind device memory to a buffer if the memory requirements are met.
    // So now we have to check those (on every allocation) and potentially recreate the buffer if the requirements
    // don't match the requested VkBuffer's properties. Note that this is the internal storage for the driver,
    // whose size may be required to larger than our requested size (even though we will only ever touch the
    // size of the region we're managing as within our block)

    VkMemoryRequirements memory_requirements = {0};
    uint32_t usage_flags = select_memory_usage(user_context, request->properties);
    int error_code = lookup_requirements(user_context, request->size, usage_flags, &memory_requirements);
    if (error_code != halide_error_code_success) {
        error(user_context) << "VulkanRegionAllocator: Failed to conform block request! Unable to lookup requirements!\n";
        return error_code;
    }

#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Buffer requirements ("
                   << "requested_size=" << (uint32_t)request->size << ", "
                   << "required_alignment=" << (uint32_t)memory_requirements.alignment << ", "
                   << "required_size=" << (uint32_t)memory_requirements.size << ")\n";
#endif

    // Enforce any alignment constraints reported by the device limits for each usage type
    if (usage_flags & VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) {
        if ((request->alignment % this->physical_device_limits.minStorageBufferOffsetAlignment) != 0) {
            request->alignment = this->physical_device_limits.minStorageBufferOffsetAlignment;
        }
    } else if (usage_flags & VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) {
        if ((request->alignment % this->physical_device_limits.minUniformBufferOffsetAlignment) != 0) {
            request->alignment = this->physical_device_limits.minUniformBufferOffsetAlignment;
        }
    }

#if defined(HL_VK_DEBUG_MEM)
    const MemoryRequest original_request = *request;
#endif

    conform_memory_request(request, memory_requirements.size, memory_requirements.alignment, config.nearest_multiple);

#if defined(HL_VK_DEBUG_MEM)
    if ((request->size != original_request.size) || (request->alignment != original_request.alignment) || (request->offset != original_request.offset)) {
        debug(nullptr) << "VulkanMemoryAllocator: Adjusting request to match requirements (\n"
                       << "  size = " << (uint64_t)original_request.size << " => " << (uint64_t)request->size << ",\n"
                       << "  alignment = " << (uint64_t)original_request.alignment << " => " << (uint64_t)request->alignment << ",\n"
                       << "  offset = " << (uint64_t)original_request.offset << " => " << (uint64_t)request->offset << ",\n"
                       << "  required.size = " << (uint64_t)memory_requirements.size << ",\n"
                       << "  required.alignment = " << (uint64_t)memory_requirements.alignment << "\n)\n";
    }
#endif

    return halide_error_code_success;
}

int VulkanMemoryAllocator::conform_region_request(void *instance_ptr, MemoryRequest *request) {

    VulkanMemoryAllocator *instance = reinterpret_cast<VulkanMemoryAllocator *>(instance_ptr);
    if (instance == nullptr) {
        return halide_error_code_success;
    }

    void *user_context = instance->owner_context;
#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Conforming region request ("
                   << "user_context=" << user_context << " "
                   << "request=" << (void *)(request) << ") ... \n";
#endif

    if ((instance->device == nullptr) || (instance->physical_device == nullptr)) {
        error(user_context) << "VulkanRegionAllocator: Unable to conform region request! Invalid device handle!\n";
        return halide_error_code_internal_error;
    }

#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanRegionAllocator: Conforming region request ("
                   << "size=" << (uint32_t)request->size << ", "
                   << "offset=" << (uint32_t)request->offset << ", "
                   << "dedicated=" << (request->dedicated ? "true" : "false") << " "
                   << "usage=" << halide_memory_usage_name(request->properties.usage) << " "
                   << "caching=" << halide_memory_caching_name(request->properties.caching) << " "
                   << "visibility=" << halide_memory_visibility_name(request->properties.visibility) << ")\n";
#endif

    return instance->conform(user_context, request);
}

int VulkanMemoryAllocator::allocate_region(void *instance_ptr, MemoryRegion *region) {

    VulkanMemoryAllocator *instance = reinterpret_cast<VulkanMemoryAllocator *>(instance_ptr);
    if (instance == nullptr) {
        return halide_error_code_success;
    }

    void *user_context = instance->owner_context;
#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Allocating region ("
                   << "user_context=" << user_context << " "
                   << "region=" << (void *)(region) << ") ... \n";
#endif

    if ((instance->device == nullptr) || (instance->physical_device == nullptr)) {
        error(user_context) << "VulkanRegionAllocator: Unable to allocate region! Invalid device handle!\n";
        return halide_error_code_internal_error;
    }

    if (region == nullptr) {
        error(user_context) << "VulkanRegionAllocator: Unable to allocate region! Invalid pointer!\n";
        return halide_error_code_internal_error;
    }

#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanRegionAllocator: Allocating region ("
                   << "size=" << (uint32_t)region->allocation.size << ", "
                   << "offset=" << (uint32_t)region->allocation.offset << ", "
                   << "dedicated=" << (region->dedicated ? "true" : "false") << " "
                   << "usage=" << halide_memory_usage_name(region->properties.usage) << " "
                   << "caching=" << halide_memory_caching_name(region->properties.caching) << " "
                   << "visibility=" << halide_memory_visibility_name(region->properties.visibility) << ")\n";
#endif

    uint32_t usage_flags = instance->select_memory_usage(user_context, region->properties);

    VkBufferCreateInfo create_info = {
        VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,  // struct type
        nullptr,                               // struct extending this
        0,                                     // create flags
        region->allocation.size,               // buffer size (in bytes)
        usage_flags,                           // buffer usage flags
        VK_SHARING_MODE_EXCLUSIVE,             // sharing mode
        0, nullptr};

    VkBuffer *buffer = (VkBuffer *)vk_host_malloc(nullptr, sizeof(VkBuffer), 0, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT, instance->alloc_callbacks);
    if (buffer == nullptr) {
        error(user_context) << "VulkanRegionAllocator: Unable to allocate region! Failed to allocate buffer handle!\n";
        return halide_error_code_out_of_memory;
    }

    VkResult result = vkCreateBuffer(instance->device, &create_info, instance->alloc_callbacks, buffer);
    if (result != VK_SUCCESS) {
        // Allocation failed ... collect unused regions and try again ...
        instance->collect(user_context);
        result = vkCreateBuffer(instance->device, &create_info, instance->alloc_callbacks, buffer);
    }
    if (result != VK_SUCCESS) {
        vk_host_free(nullptr, buffer, instance->alloc_callbacks);
        buffer = nullptr;
        error(user_context) << "VulkanRegionAllocator: Failed to create buffer!\n\t"
                            << "vkCreateBuffer returned: " << vk_get_error_name(result) << "\n";
        return halide_error_code_device_malloc_failed;
    }

    // NOTE: Vulkan will only allow us to bind device memory to a buffer if the memory requirements are met.
    // So now we have to check those (on every allocation) and potentially recreate the buffer if the requirements
    // don't match the requested VkBuffer's properties. Note that this is the internal storage for the driver,
    // whose size may be required to larger than our requested size (even though we will only ever touch the
    // size of the region we're managing as within our block)
    VkMemoryRequirements memory_requirements = {0};
    vkGetBufferMemoryRequirements(instance->device, *buffer, &memory_requirements);

#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Buffer requirements ("
                   << "requested_size=" << (uint32_t)region->allocation.size << ", "
                   << "required_alignment=" << (uint32_t)memory_requirements.alignment << ", "
                   << "required_size=" << (uint32_t)memory_requirements.size << ")\n";
#endif

    if (memory_requirements.size > region->allocation.size) {
        vkDestroyBuffer(instance->device, *buffer, instance->alloc_callbacks);
#ifdef DEBUG_RUNTIME
        debug(nullptr) << "VulkanMemoryAllocator: Reallocating buffer to match required size ("
                       << (uint64_t)region->allocation.size << " => " << (uint64_t)memory_requirements.size << " bytes) ...\n";
#endif
        create_info.size = memory_requirements.size;
        VkResult result = vkCreateBuffer(instance->device, &create_info, instance->alloc_callbacks, buffer);
        if (result != VK_SUCCESS) {
            error(user_context) << "VulkanRegionAllocator: Failed to recreate buffer!\n\t"
                                << "vkCreateBuffer returned: " << vk_get_error_name(result) << "\n";
            return halide_error_code_device_malloc_failed;
        }
    }

#ifdef DEBUG_RUNTIME
    debug(nullptr) << "vkCreateBuffer: Created buffer for device region (" << (uint64_t)region->allocation.size << " bytes) ...\n";
#endif

    RegionAllocator *region_allocator = RegionAllocator::find_allocator(user_context, region);
    if (region_allocator == nullptr) {
        error(user_context) << "VulkanBlockAllocator: Unable to allocate region! Invalid region allocator!\n";
        return halide_error_code_internal_error;
    }

    BlockResource *block_resource = region_allocator->block_resource();
    if (block_resource == nullptr) {
        error(user_context) << "VulkanBlockAllocator: Unable to allocate region! Invalid block resource handle!\n";
        return halide_error_code_internal_error;
    }

    VulkanDeviceMemoryBlock *mem_block = reinterpret_cast<VulkanDeviceMemoryBlock *>(block_resource->memory.handle);
    if ((mem_block == nullptr) || (mem_block->memory == VK_NULL_HANDLE)) {
        error(user_context) << "VulkanBlockAllocator: Unable to allocate region! Invalid device memory handle!\n";
        return halide_error_code_internal_error;
    }

    // Finally, bind buffer to the device memory
    result = vkBindBufferMemory(instance->device, *buffer, mem_block->memory, region->allocation.offset);
    if (result != VK_SUCCESS) {
        error(user_context) << "VulkanRegionAllocator: Failed to bind buffer!\n\t"
                            << "vkBindBufferMemory returned: " << vk_get_error_name(result) << "\n";
        return halide_error_code_generic_error;
    }

    region->handle = (void *)buffer;
    region->is_owner = true;
    instance->region_byte_count += region->allocation.size;
    instance->region_count++;
    return halide_error_code_success;
}

int VulkanMemoryAllocator::deallocate_region(void *instance_ptr, MemoryRegion *region) {
    VulkanMemoryAllocator *instance = reinterpret_cast<VulkanMemoryAllocator *>(instance_ptr);
    if (instance == nullptr) {
        return halide_error_code_success;
    }

    void *user_context = instance->owner_context;
#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Deallocating region ("
                   << "user_context=" << user_context << " "
                   << "region=" << (void *)(region) << ") ... \n";
#endif

    if ((instance->device == nullptr) || (instance->physical_device == nullptr)) {
        error(user_context) << "VulkanRegionAllocator: Unable to deallocate region! Invalid device handle!\n";
        return halide_error_code_internal_error;
    }

    if (region == nullptr) {
        error(user_context) << "VulkanRegionAllocator: Unable to deallocate region! Invalid pointer!\n";
        return halide_error_code_internal_error;
    }

#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanRegionAllocator: Deallocating region ("
                   << "size=" << (uint32_t)region->allocation.size << ", "
                   << "offset=" << (uint32_t)region->allocation.offset << ", "
                   << "dedicated=" << (region->dedicated ? "true" : "false") << " "
                   << "usage=" << halide_memory_usage_name(region->properties.usage) << " "
                   << "caching=" << halide_memory_caching_name(region->properties.caching) << " "
                   << "visibility=" << halide_memory_visibility_name(region->properties.visibility) << ")\n";
#endif

    if (region->handle == nullptr) {
        error(user_context) << "VulkanRegionAllocator: Unable to deallocate region! Invalid handle!\n";
        return halide_error_code_internal_error;
    }

    VkBuffer *buffer = reinterpret_cast<VkBuffer *>(region->handle);
    if (buffer == nullptr) {
        error(user_context) << "VulkanRegionAllocator: Unable to deallocate region! Invalid buffer handle!\n";
        return halide_error_code_internal_error;
    }

    vkDestroyBuffer(instance->device, *buffer, instance->alloc_callbacks);
#ifdef DEBUG_RUNTIME
    debug(nullptr) << "vkDestroyBuffer: Destroyed buffer for device region (" << (uint64_t)region->allocation.size << " bytes) ...\n";
#endif
    halide_error_code_t error_code = halide_error_code_success;
    region->handle = nullptr;
    if (instance->region_count > 0) {
        instance->region_count--;
    } else {
        error(user_context) << "VulkanRegionAllocator: Region counter invalid ... resetting to zero!\n";
        instance->region_count = 0;
        error_code = halide_error_code_internal_error;
    }

    if (int64_t(instance->region_byte_count) - int64_t(region->allocation.size) >= 0) {
        instance->region_byte_count -= region->allocation.size;
    } else {
        error(user_context) << "VulkanRegionAllocator: Region byte counter invalid ... resetting to zero!\n";
        instance->region_byte_count = 0;
        error_code = halide_error_code_internal_error;
    }
    vk_host_free(nullptr, buffer, instance->alloc_callbacks);
    buffer = nullptr;
    return error_code;
}

size_t VulkanMemoryAllocator::regions_allocated() const {
    return region_count;
}

size_t VulkanMemoryAllocator::bytes_allocated_for_regions() const {
    return region_byte_count;
}

uint32_t VulkanMemoryAllocator::select_memory_usage(void *user_context, MemoryProperties properties) const {
    uint32_t result = 0;
    switch (properties.usage) {
    case MemoryUsage::UniformStorage:
        result |= VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
        break;
    case MemoryUsage::DynamicStorage:
    case MemoryUsage::StaticStorage:
        result |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        break;
    case MemoryUsage::TransferSrc:
        result |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        break;
    case MemoryUsage::TransferDst:
        result |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        break;
    case MemoryUsage::TransferSrcDst:
        result |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        break;
    case MemoryUsage::DefaultUsage:
    case MemoryUsage::InvalidUsage:
    default:
        error(user_context) << "VulkanRegionAllocator: Unable to convert type! Invalid memory usage request!\n\t"
                            << "usage=" << halide_memory_usage_name(properties.usage) << "\n";
        return invalid_usage_flags;
    };

    if (result == invalid_usage_flags) {
        error(user_context) << "VulkanRegionAllocator: Failed to find appropriate memory usage for given properties:\n\t"
                            << "usage=" << halide_memory_usage_name(properties.usage) << " "
                            << "caching=" << halide_memory_caching_name(properties.caching) << " "
                            << "visibility=" << halide_memory_visibility_name(properties.visibility) << "\n";
        return invalid_usage_flags;
    }

    return result;
}

// --------------------------------------------------------------------------

namespace {

// --------------------------------------------------------------------------
// Halide System allocator for host allocations
void *vk_system_malloc(void *user_context, size_t size) {
    return malloc(size);
}

void vk_system_free(void *user_context, void *ptr) {
    free(ptr);
}

// Vulkan host-side allocation
void *vk_host_malloc(void *user_context, size_t size, size_t alignment, VkSystemAllocationScope scope, const VkAllocationCallbacks *callbacks) {
    if (callbacks) {
        return callbacks->pfnAllocation(user_context, size, alignment, scope);
    } else {
        return vk_system_malloc(user_context, size);
    }
}

void vk_host_free(void *user_context, void *ptr, const VkAllocationCallbacks *callbacks) {
    if (callbacks) {
        return callbacks->pfnFree(user_context, ptr);
    } else {
        return vk_system_free(user_context, ptr);
    }
}

VulkanMemoryAllocator *vk_create_memory_allocator(void *user_context,
                                                  VkDevice device,
                                                  VkPhysicalDevice physical_device,
                                                  const VkAllocationCallbacks *alloc_callbacks) {

    SystemMemoryAllocatorFns system_allocator = {vk_system_malloc, vk_system_free};
    VulkanMemoryConfig config = memory_allocator_config;

    // Parse the allocation config string (if specified).
    //
    // `HL_VK_ALLOC_CONFIG=N:N:N` will tell Halide to configure the Vulkan memory
    // allocator use the given constraints specified as three integer values
    // separated by a `:` or `;`. These values correspond to `minimum_block_size`,
    // `maximum_block_size` and `maximum_block_count`.
    //
    const char *alloc_config = vk_get_alloc_config_internal(user_context);
    if (!StringUtils::is_empty(alloc_config)) {
        StringTable alloc_config_values;
        alloc_config_values.parse(user_context, alloc_config, HL_VK_ENV_DELIM);
        if (alloc_config_values.size() > 0) {
            config.maximum_pool_size = atoi(alloc_config_values[0]) * 1024 * 1024;
            print(user_context) << "Vulkan: Configuring allocator with " << (uint32_t)config.maximum_pool_size << " for maximum pool size (in bytes)\n";
        }
        if (alloc_config_values.size() > 1) {
            config.minimum_block_size = atoi(alloc_config_values[1]) * 1024 * 1024;
            print(user_context) << "Vulkan: Configuring allocator with " << (uint32_t)config.minimum_block_size << " for minimum block size (in bytes)\n";
        }
        if (alloc_config_values.size() > 2) {
            config.maximum_block_size = atoi(alloc_config_values[2]) * 1024 * 1024;
            print(user_context) << "Vulkan: Configuring allocator with " << (uint32_t)config.maximum_block_size << " for maximum block size (in bytes)\n";
        }
        if (alloc_config_values.size() > 3) {
            config.maximum_block_count = atoi(alloc_config_values[3]);
            print(user_context) << "Vulkan: Configuring allocator with " << (uint32_t)config.maximum_block_count << " for maximum block count\n";
        }
        if (alloc_config_values.size() > 4) {
            config.nearest_multiple = atoi(alloc_config_values[4]);
            print(user_context) << "Vulkan: Configuring allocator with " << (uint32_t)config.nearest_multiple << " for nearest multiple\n";
        }
    }

    return VulkanMemoryAllocator::create(user_context,
                                         config, device, physical_device,
                                         system_allocator, alloc_callbacks);
}

int vk_destroy_memory_allocator(void *user_context, VulkanMemoryAllocator *allocator) {
    if (allocator != nullptr) {
        allocator->collect(user_context);
        VulkanMemoryAllocator::destroy(user_context, allocator);
        allocator = nullptr;
    }
    return halide_error_code_success;
}

VulkanBufferRegion *vk_allocate_buffer_region(void *user_context,
                                              halide_vulkan_memory_allocator *allocator,
                                              uint64_t size,
                                              uint32_t usage_flags,
                                              uint32_t required_memory_flags,
                                              uint32_t preferred_memory_flags) {
    if ((allocator == nullptr) || (allocator->allocate == nullptr)) {
        error(user_context) << "Vulkan: Invalid memory allocator interface!\n";
        return nullptr;
    }

    const VkAllocationCallbacks *callbacks = halide_vulkan_get_allocation_callbacks(user_context);
    VulkanBufferRegion *region = reinterpret_cast<VulkanBufferRegion *>(
        vk_host_malloc(user_context, sizeof(VulkanBufferRegion), 0, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT, callbacks));
    if (region == nullptr) {
        error(user_context) << "Vulkan: Failed to allocate host tracking struct for buffer region!\n";
        return nullptr;
    }
    memset(region, 0, sizeof(VulkanBufferRegion));

    int err = allocator->allocate(
        user_context, allocator,
        size, usage_flags, required_memory_flags, preferred_memory_flags,
        &region->allocation.buffer, &region->allocation.host_ptr, &region->allocation.alloc_handle);
    if ((err != halide_error_code_success) || (region->allocation.buffer == VK_NULL_HANDLE)) {
        vk_host_free(user_context, region, callbacks);
        return nullptr;
    }

    region->allocation.size = size;
    region->allocator = allocator;
    region->owner = region;
    region->indexing_offset = 0;
    region->ref_count = 1;
    return region;
}

int vk_free_buffer_region(void *user_context,
                          halide_vulkan_memory_allocator *fallback_allocator,
                          VulkanBufferRegion *region) {
    if (region == nullptr) {
        return halide_error_code_success;
    }
    VulkanBufferRegion *owner = region->owner ? region->owner : region;
    const VkAllocationCallbacks *callbacks = halide_vulkan_get_allocation_callbacks(user_context);
    if (region != owner) {
        vk_host_free(user_context, region, callbacks);
    }
    if (owner->ref_count > 1) {
        owner->ref_count--;
        return halide_error_code_success;
    }
    owner->ref_count = 0;
    halide_vulkan_memory_allocator *allocator = owner->allocator ? owner->allocator : fallback_allocator;
    int err = halide_error_code_success;
    if ((allocator != nullptr) && (allocator->deallocate != nullptr) && (owner->allocation.buffer != VK_NULL_HANDLE)) {
        err = allocator->deallocate(user_context, allocator, owner->allocation.buffer, owner->allocation.alloc_handle);
    }
    vk_host_free(user_context, owner, callbacks);
    return err;
}

int default_vulkan_allocator_allocate(void *user_context,
                                      halide_vulkan_memory_allocator *allocator,
                                      uint64_t size,
                                      uint32_t usage_flags,
                                      uint32_t required_memory_flags,
                                      uint32_t preferred_memory_flags,
                                      VkBuffer *out_buffer,
                                      void **out_host_ptr,
                                      void **out_alloc_handle) {
    if ((allocator == nullptr) || (allocator->user_data == nullptr) ||
        (out_buffer == nullptr) || (out_host_ptr == nullptr) || (out_alloc_handle == nullptr)) {
        error(user_context) << "Vulkan: Default memory allocator called with invalid arguments!\n";
        return halide_error_code_device_malloc_failed;
    }

    VulkanMemoryAllocator *impl = reinterpret_cast<VulkanMemoryAllocator *>(allocator->user_data);
    MemoryRequest internal_req = {0};
    internal_req.size = static_cast<size_t>(size);

    if (usage_flags & VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) {
        internal_req.properties.usage = MemoryUsage::UniformStorage;
    } else if ((usage_flags & (VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT)) ==
               (VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
        internal_req.properties.usage = MemoryUsage::TransferSrcDst;
    } else if (usage_flags & VK_BUFFER_USAGE_TRANSFER_SRC_BIT) {
        internal_req.properties.usage = MemoryUsage::TransferSrc;
    } else if (usage_flags & VK_BUFFER_USAGE_TRANSFER_DST_BIT) {
        internal_req.properties.usage = MemoryUsage::TransferDst;
    } else {
        internal_req.properties.usage = MemoryUsage::DynamicStorage;
    }

    const bool wants_host = (required_memory_flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
    const bool wants_cached = ((preferred_memory_flags | required_memory_flags) & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0;
    const bool wants_coherent = (required_memory_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;

    if (!wants_host) {
        internal_req.properties.visibility = MemoryVisibility::DeviceOnly;
    } else if (wants_cached) {
        internal_req.properties.visibility = MemoryVisibility::DeviceToHost;
    } else {
        internal_req.properties.visibility = MemoryVisibility::HostToDevice;
    }

    if (wants_cached) {
        internal_req.properties.caching = wants_coherent ? MemoryCaching::CachedCoherent : MemoryCaching::Cached;
    } else if (wants_coherent) {
        internal_req.properties.caching = MemoryCaching::UncachedCoherent;
    } else {
        internal_req.properties.caching = MemoryCaching::Uncached;
    }

    MemoryRegion *region = impl->reserve(user_context, internal_req);
    if ((region == nullptr) || (region->handle == nullptr)) {
        return halide_error_code_device_malloc_failed;
    }

    void *mapped = nullptr;
    if (wants_host) {
        mapped = impl->map(user_context, region);
        if (mapped == nullptr) {
            impl->reclaim(user_context, region);
            return halide_error_code_device_malloc_failed;
        }
    }

    *out_buffer = *reinterpret_cast<VkBuffer *>(region->handle);
    *out_host_ptr = mapped;
    *out_alloc_handle = region;
    return halide_error_code_success;
}

int default_vulkan_allocator_deallocate(void *user_context,
                                        halide_vulkan_memory_allocator *allocator,
                                        VkBuffer buffer,
                                        void *alloc_handle) {
    if ((allocator == nullptr) || (allocator->user_data == nullptr) || (alloc_handle == nullptr)) {
        return halide_error_code_success;
    }
    VulkanMemoryAllocator *impl = reinterpret_cast<VulkanMemoryAllocator *>(allocator->user_data);
    MemoryRegion *region = reinterpret_cast<MemoryRegion *>(alloc_handle);
    return halide_can_reuse_device_allocations(user_context) ? impl->release(user_context, region) : impl->reclaim(user_context, region);
}

// --------------------------------------------------------------------------

int vk_clear_device_buffer(void *user_context,
                           VkCommandBuffer command_buffer,
                           VkQueue command_queue,
                           VkBuffer device_buffer) {

#ifdef DEBUG_RUNTIME
    debug(user_context)
        << " vk_clear_device_buffer (user_context: " << user_context << ", "
        << "command_buffer: " << (void *)command_buffer << ", "
        << "command_queue: " << (void *)command_queue << ", "
        << "device_buffer: " << (void *)(uintptr_t)vk_buffer_to_uint64(device_buffer) << ")\n";
#endif

    // begin the command buffer
    VkCommandBufferBeginInfo command_buffer_begin_info =
        {
            VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,  // struct type
            nullptr,                                      // pointer to struct extending this
            VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,  // flags
            nullptr                                       // pointer to parent command buffer
        };

    VkResult result = vkBeginCommandBuffer(command_buffer, &command_buffer_begin_info);
    if (result != VK_SUCCESS) {
        error(user_context) << "Vulkan: vkBeginCommandBuffer returned " << vk_get_error_name(result) << "\n";
        return halide_error_code_generic_error;
    }

    // fill buffer with zero values up to the size of the buffer
    vkCmdFillBuffer(command_buffer, device_buffer, 0, VK_WHOLE_SIZE, 0);

    // end the command buffer
    result = vkEndCommandBuffer(command_buffer);
    if (result != VK_SUCCESS) {
        error(user_context) << "Vulkan: vkEndCommandBuffer returned " << vk_get_error_name(result) << "\n";
        return halide_error_code_generic_error;
    }

    // submit the command buffer
    VkSubmitInfo submit_info =
        {
            VK_STRUCTURE_TYPE_SUBMIT_INFO,  // struct type
            nullptr,                        // pointer to struct extending this
            0,                              // wait semaphore count
            nullptr,                        // semaphores
            nullptr,                        // pipeline stages where semaphore waits occur
            1,                              // how many command buffers to execute
            &command_buffer,                // the command buffers
            0,                              // number of semaphores to signal
            nullptr                         // the semaphores to signal
        };

    result = vkQueueSubmit(command_queue, 1, &submit_info, VK_NULL_HANDLE);
    if (result != VK_SUCCESS) {
        error(user_context) << "Vulkan: vkQueueSubmit returned " << vk_get_error_name(result) << "\n";
        return halide_error_code_generic_error;
    }

    // wait for memset to finish
    result = vkQueueWaitIdle(command_queue);
    if (result != VK_SUCCESS) {
        error(user_context) << "Vulkan: vkQueueWaitIdle returned " << vk_get_error_name(result) << "\n";
        return halide_error_code_generic_error;
    }

    return halide_error_code_success;
}

// --------------------------------------------------------------------------

}  // namespace
}  // namespace Vulkan
}  // namespace Internal
}  // namespace Runtime
}  // namespace Halide

// --------------------------------------------------------------------------

extern "C" {

// --------------------------------------------------------------------------

WEAK void halide_vulkan_set_allocation_callbacks(const VkAllocationCallbacks *callbacks) {
    using namespace Halide::Runtime::Internal::Vulkan;
    ScopedSpinLock lock(&custom_allocation_callbacks_lock);
    custom_allocation_callbacks = callbacks;
}

WEAK const VkAllocationCallbacks *halide_vulkan_get_allocation_callbacks(void *user_context) {
    using namespace Halide::Runtime::Internal::Vulkan;
    ScopedSpinLock lock(&custom_allocation_callbacks_lock);
    return custom_allocation_callbacks;
}

WEAK halide_vulkan_memory_allocator *halide_default_vulkan_create_memory_allocator(
    void *user_context,
    VkInstance instance,
    VkDevice device,
    VkPhysicalDevice physical_device) {
    using namespace Halide::Runtime::Internal::Vulkan;
    if ((device == VK_NULL_HANDLE) || (physical_device == VK_NULL_HANDLE)) {
        error(user_context) << "Vulkan: Cannot create memory allocator with null device handles!\n";
        return nullptr;
    }
    if (vk_ensure_vulkan_functions_loaded(user_context, instance, device) != halide_error_code_success) {
        return nullptr;
    }
    const VkAllocationCallbacks *callbacks = halide_vulkan_get_allocation_callbacks(user_context);
    halide_vulkan_memory_allocator *api = reinterpret_cast<halide_vulkan_memory_allocator *>(
        vk_host_malloc(user_context, sizeof(halide_vulkan_memory_allocator), 0, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT, callbacks));
    if (api == nullptr) {
        error(user_context) << "Vulkan: Out of host memory creating allocator!\n";
        return nullptr;
    }
    VulkanMemoryAllocator *impl = vk_create_memory_allocator(user_context, device, physical_device, callbacks);
    if (impl == nullptr) {
        vk_host_free(user_context, api, callbacks);
        return nullptr;
    }
    api->user_data = impl;
    api->allocate = default_vulkan_allocator_allocate;
    api->deallocate = default_vulkan_allocator_deallocate;
    return api;
}

WEAK int halide_default_vulkan_destroy_memory_allocator(
    void *user_context,
    halide_vulkan_memory_allocator *allocator) {
    using namespace Halide::Runtime::Internal::Vulkan;
    if (allocator == nullptr) {
        return halide_error_code_success;
    }
    VulkanMemoryAllocator *impl = reinterpret_cast<VulkanMemoryAllocator *>(allocator->user_data);
    int err = vk_destroy_memory_allocator(user_context, impl);
    const VkAllocationCallbacks *callbacks = halide_vulkan_get_allocation_callbacks(user_context);
    vk_host_free(user_context, allocator, callbacks);
    return err;
}

}  // extern "C"

namespace Halide {
namespace Runtime {
namespace Internal {
namespace Vulkan {

WEAK halide_vulkan_create_memory_allocator_t create_memory_allocator = halide_default_vulkan_create_memory_allocator;
WEAK halide_vulkan_destroy_memory_allocator_t destroy_memory_allocator = halide_default_vulkan_destroy_memory_allocator;

}  // namespace Vulkan
}  // namespace Internal
}  // namespace Runtime
}  // namespace Halide

extern "C" {

WEAK halide_vulkan_memory_allocator *halide_vulkan_create_memory_allocator(
    void *user_context,
    VkInstance instance,
    VkDevice device,
    VkPhysicalDevice physical_device) {
    return Halide::Runtime::Internal::Vulkan::create_memory_allocator(user_context, instance, device, physical_device);
}

WEAK halide_vulkan_create_memory_allocator_t halide_set_vulkan_create_memory_allocator(
    halide_vulkan_create_memory_allocator_t handler) {
    halide_vulkan_create_memory_allocator_t result = Halide::Runtime::Internal::Vulkan::create_memory_allocator;
    Halide::Runtime::Internal::Vulkan::create_memory_allocator = handler;
    return result;
}

WEAK int halide_vulkan_destroy_memory_allocator(
    void *user_context,
    halide_vulkan_memory_allocator *allocator) {
    return Halide::Runtime::Internal::Vulkan::destroy_memory_allocator(user_context, allocator);
}

WEAK halide_vulkan_destroy_memory_allocator_t halide_set_vulkan_destroy_memory_allocator(
    halide_vulkan_destroy_memory_allocator_t handler) {
    halide_vulkan_destroy_memory_allocator_t result = Halide::Runtime::Internal::Vulkan::destroy_memory_allocator;
    Halide::Runtime::Internal::Vulkan::destroy_memory_allocator = handler;
    return result;
}

// --------------------------------------------------------------------------

}  // extern "C"

#endif  // HALIDE_RUNTIME_VULKAN_MEMORY_H
