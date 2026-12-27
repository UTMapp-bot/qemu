/*
 * QEMU Hypervisor.framework support
 *
 * This work is licensed under the terms of the GNU GPL, version 2.  See
 * the COPYING file in the top-level directory.
 *
 * Contributions after 2012-01-13 are licensed under the terms of the
 * GNU GPL, version 2 or (at your option) any later version.
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "qapi/error.h"
#include "qapi/qapi-type-infos-common.h"
#include "qapi/qapi-visit-common.h"
#include "accel/accel-ops.h"
#include "exec/cpu-common.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "system/ramblock.h"
#include "system/hvf.h"
#include "system/hvf_int.h"
#include "hw/core/cpu.h"
#include "hw/core/boards.h"
#include "system/system.h"
#include "trace.h"
#ifdef HOST_X86_64
#include <mach/mach.h>
#include <mach/mach_vm.h>
#endif

bool hvf_allowed;
bool hvf_kernel_irqchip;
bool hvf_nested_virt;
bool hvf_tso_mode;
static bool hvf_kernel_irqchip_override;
static uint32_t hvf_ipa_granule_size;

/* RAM that is not page aligned, so every access to it exits to QEMU */
typedef struct HVFUnmappedRAM {
    hwaddr start;
    hwaddr size;
    QLIST_ENTRY(HVFUnmappedRAM) next;
} HVFUnmappedRAM;

static QLIST_HEAD(, HVFUnmappedRAM) hvf_unmapped_ram =
    QLIST_HEAD_INITIALIZER(hvf_unmapped_ram);

void hvf_nested_virt_enable(bool nested_virt)
{
    hvf_nested_virt = nested_virt;
}

const char *hvf_return_string(hv_return_t ret)
{
    switch (ret) {
    case HV_SUCCESS:      return "HV_SUCCESS";
    case HV_ERROR:        return "HV_ERROR";
    case HV_BUSY:         return "HV_BUSY";
    case HV_BAD_ARGUMENT: return "HV_BAD_ARGUMENT";
    case HV_NO_RESOURCES: return "HV_NO_RESOURCES";
    case HV_NO_DEVICE:    return "HV_NO_DEVICE";
    case HV_UNSUPPORTED:  return "HV_UNSUPPORTED";
    case HV_DENIED:       return "HV_DENIED";
    default:              return "[unknown hv_return value]";
    }
}

void assert_hvf_ok_impl(hv_return_t ret, const char *file, unsigned int line,
                        const char *exp)
{
    if (ret == HV_SUCCESS) {
        return;
    }

    error_report("Error: %s = %s (0x%x, at %s:%u)",
        exp, hvf_return_string(ret), ret, file, line);

    abort();
}

uint32_t hvf_get_ipa_granule_size(void)
{
    return hvf_ipa_granule_size;
}

/* The unit in which guest physical memory can be mapped and protected */
uint64_t hvf_stage2_page_size(void)
{
    return hvf_ipa_granule_size ?: qemu_real_host_page_size();
}

static bool hvf_section_is_aligned(MemoryRegionSection *section)
{
    uint64_t page_size = hvf_stage2_page_size();

    return QEMU_IS_ALIGNED(section->offset_within_address_space, page_size) &&
           QEMU_IS_ALIGNED(int128_get64(section->size), page_size);
}

#ifdef HOST_X86_64
/*
 * Intel Hypervisor.framework refuses hv_vm_map() with HV_MEMORY_EXEC when the
 * host mapping's maximum protection lacks execute.  virtio-gpu blobs shared
 * from the render server are mapped read/write only, so check the host
 * entries backing [mem, mem + size) and leave EXEC out for such memory.
 */
static bool hvf_host_mem_executable(void *mem, uint64_t size)
{
    mach_vm_address_t addr = (mach_vm_address_t)mem;
    mach_vm_address_t end = addr + size;

    while (addr < end) {
        mach_vm_address_t start = addr;
        mach_vm_size_t len = 0;
        natural_t depth = 1;
        vm_region_submap_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;

        if (mach_vm_region_recurse(mach_task_self(), &start, &len, &depth,
                                   (vm_region_recurse_info_t)&info,
                                   &count) != KERN_SUCCESS ||
            start > addr) {
            return true;
        }
        if (!(info.max_protection & VM_PROT_EXECUTE)) {
            return false;
        }
        addr = start + len;
    }
    return true;
}
#endif

static void do_hv_vm_protect(hwaddr start, size_t size,
                             hv_memory_flags_t flags)
{
    intptr_t page_mask = -(intptr_t)hvf_stage2_page_size();
    hv_return_t ret;

    trace_hvf_vm_protect(start, size, flags,
                         flags & HV_MEMORY_READ  ? 'R' : '-',
                         flags & HV_MEMORY_WRITE ? 'W' : '-',
                         flags & HV_MEMORY_EXEC  ? 'X' : '-');
    g_assert(!((uintptr_t)start & ~page_mask));
    g_assert(!(size & ~page_mask));

    ret = hv_vm_protect(start, size, flags);
#ifdef HOST_X86_64
    if (ret != HV_SUCCESS && (flags & HV_MEMORY_EXEC)) {
        /* Mapped without EXEC, see hvf_set_phys_mem() */
        ret = hv_vm_protect(start, size, flags & ~HV_MEMORY_EXEC);
    }
#endif
    assert_hvf_ok(ret);
}

void hvf_protect_clean_range(hwaddr addr, size_t size)
{
    do_hv_vm_protect(addr, size, HV_MEMORY_READ | HV_MEMORY_EXEC);
}

void hvf_unprotect_dirty_range(hwaddr addr, size_t size)
{
    hvf_nested_mem_lock();
    do_hv_vm_protect(addr, size,
                     HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC);
    hvf_nested_mem_writable(addr, size);
    hvf_nested_mem_unlock();
}

/* Whether @addr is in RAM that could not be mapped. Called with the BQL. */
bool hvf_is_unmapped_ram(hwaddr addr)
{
    HVFUnmappedRAM *r;

    QLIST_FOREACH(r, &hvf_unmapped_ram, next) {
        if (addr >= r->start && addr - r->start < r->size) {
            return true;
        }
    }
    return false;
}

static void hvf_track_unmapped_ram(hwaddr start, hwaddr size, bool add)
{
    HVFUnmappedRAM *r;

    if (add) {
        r = g_new(HVFUnmappedRAM, 1);
        r->start = start;
        r->size = size;
        QLIST_INSERT_HEAD(&hvf_unmapped_ram, r, next);
        return;
    }

    QLIST_FOREACH(r, &hvf_unmapped_ram, next) {
        if (r->start == start && r->size == size) {
            QLIST_REMOVE(r, next);
            g_free(r);
            return;
        }
    }
}

static void hvf_set_phys_mem(MemoryRegionSection *section, bool add)
{
    MemoryRegion *area = section->mr;
    bool writable = !area->readonly && !area->rom_device;
    hv_memory_flags_t flags;
    uint64_t gpa = section->offset_within_address_space;
    uint64_t size = int128_get64(section->size);
    hv_return_t ret;
    void *mem;

    if (!memory_region_is_ram(area)) {
        if (writable) {
            return;
        } else if (!memory_region_is_romd(area)) {
            /*
             * If the memory device is not in romd_mode, then we actually want
             * to remove the hvf memory slot so all accesses will trap.
             */
             add = false;
        }
    }

    if (!hvf_section_is_aligned(section)) {
        /*
         * Not page aligned, so we can not map as RAM.  There is nothing to
         * unmap either: hv_vm_unmap() would refuse such a range.
         */
        if (add) {
            warn_report("hvf: cannot map 0x%" PRIx64 "-0x%" PRIx64 " (%s), it "
                        "is not aligned to the page size (0x%" PRIx64 ")",
                        gpa, gpa + size, memory_region_name(area),
                        hvf_stage2_page_size());
        }
        if (memory_region_is_ram(area)) {
            hvf_track_unmapped_ram(gpa, size, add);
        }
        return;
    }

    if (!add) {
        trace_hvf_vm_unmap(gpa, size);
        ret = hv_vm_unmap(gpa, size);
        assert_hvf_ok(ret);
        hvf_nested_mem_removed(gpa, size);
        return;
    }

    flags = HV_MEMORY_READ | HV_MEMORY_EXEC | (writable ? HV_MEMORY_WRITE : 0);
    mem = memory_region_get_ram_ptr(area) + section->offset_within_region;

#ifdef HOST_X86_64
    if (!hvf_host_mem_executable(mem, size)) {
        flags &= ~HV_MEMORY_EXEC;
    }
#endif

    /*
     * mlockall() returns ENOSYS on macOS, and left alone the host compresses
     * guest RAM until every touch faults, so honour -overcommit mem-lock=on
     * for each RAM mapping.  Not for memory that a device brings itself, such
     * as what is behind the hostmem BAR of virtio-gpu, which can be larger
     * than the RAM of the host.
     */
    if (should_mlock(mlock_state) && memory_region_is_ram(area) &&
        area->ram_block && !(area->ram_block->flags & RAM_PREALLOC) &&
        mlock(mem, size) < 0) {
        error_report_once("hvf: mlock of guest RAM failed: %s",
                          strerror(errno));
    }

    trace_hvf_vm_map(gpa, size, mem, flags,
                     flags & HV_MEMORY_READ ?  'R' : '-',
                     flags & HV_MEMORY_WRITE ? 'W' : '-',
                     flags & HV_MEMORY_EXEC ?  'X' : '-');
    ret = hv_vm_map(mem, gpa, size, flags);
    assert_hvf_ok(ret);
    if (writable && memory_region_get_dirty_log_mask(area)) {
        hvf_nested_mem_lock();
        hvf_nested_mem_writable(gpa, size);
        hvf_nested_mem_unlock();
    }
}

/*
 * Whether the section is memory for the guest. A ROM device is not while it is
 * out of ROMD mode, like a flash that processes a command.
 */
static bool hvf_section_has_memory(MemoryRegionSection *section)
{
    return memory_region_is_ram(section->mr) ||
           memory_region_is_romd(section->mr);
}

/* Whether the guest may write to the section without exiting to QEMU */
static bool hvf_section_is_writable(MemoryRegionSection *section)
{
    return memory_region_is_ram(section->mr) && !section->mr->readonly;
}

static void hvf_log_start(MemoryListener *listener,
                          MemoryRegionSection *section, int old, int new)
{
    assert(new != 0);
    if (old == 0 && hvf_section_has_memory(section) &&
        hvf_section_is_aligned(section)) {
        hvf_protect_clean_range(section->offset_within_address_space,
                                int128_get64(section->size));
        hvf_nested_mem_removed(section->offset_within_address_space,
                               int128_get64(section->size));
    }
}

static void hvf_log_stop(MemoryListener *listener,
                         MemoryRegionSection *section, int old, int new)
{
    assert(old != 0);
    /*
     * ROMs and ROM devices are logged too, but must stay read-only: a write
     * that does not exit never reaches the device, and a pflash is left
     * waiting for commands it does not see.
     */
    if (new == 0 && hvf_section_is_aligned(section) &&
        hvf_section_is_writable(section)) {
        do_hv_vm_protect(section->offset_within_address_space,
                         int128_get64(section->size),
                         HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC);
        hvf_nested_mem_untracked(section->offset_within_address_space,
                                 int128_get64(section->size));
    }
}

static void hvf_log_clear(MemoryListener *listener,
                          MemoryRegionSection *section)
{
    uint64_t page_size = hvf_stage2_page_size();
    hwaddr start = section->offset_within_address_space;
    hwaddr end = start + int128_get64(section->size);

    if (!hvf_section_has_memory(section) || hvf_is_unmapped_ram(start)) {
        return;
    }

    /*
     * The dirty page bits within section are being cleared.
     * Some number of those pages may have been dirtied and
     * the write permission enabled.  Reset the range read-only.
     *
     * Displays clear what they have drawn, which can end anywhere in a page.
     * What is mapped consists of whole pages, so rounding stays within it.
     */
    start = QEMU_ALIGN_DOWN(start, page_size);
    end = QEMU_ALIGN_UP(end, page_size);
    hvf_nested_mem_lock();
    hvf_protect_clean_range(start, end - start);
    hvf_nested_mem_cleaned(start, end - start);
    hvf_nested_mem_unlock();
}

static void hvf_region_add(MemoryListener *listener,
                           MemoryRegionSection *section)
{
    hvf_set_phys_mem(section, true);
}

static void hvf_region_del(MemoryListener *listener,
                           MemoryRegionSection *section)
{
    hvf_set_phys_mem(section, false);
}

static void hvf_commit(MemoryListener *listener)
{
    hvf_nested_mem_commit();
}

static MemoryListener hvf_memory_listener = {
    .name = "hvf",
    .priority = MEMORY_LISTENER_PRIORITY_ACCEL,
    .commit = hvf_commit,
    .region_add = hvf_region_add,
    .region_del = hvf_region_del,
    .log_start = hvf_log_start,
    .log_stop = hvf_log_stop,
    .log_clear = hvf_log_clear,
};

static int hvf_accel_init(AccelState *as, MachineState *ms)
{
    hv_return_t ret;
    HVFState *s = HVF_STATE(as);
    int pa_range = 36;
    MachineClass *mc = MACHINE_GET_CLASS(ms);


    if (mc->get_physical_address_range) {
        pa_range = mc->get_physical_address_range(ms,
            hvf_arch_get_default_ipa_bit_size(), hvf_arch_get_max_ipa_bit_size());
        if (pa_range < 0) {
            return -EINVAL;
        }
    }

    if (mc->get_kernel_irqchip_default) {
        bool kernel_irqchip_default = mc->get_kernel_irqchip_default(ms);
        if (!hvf_kernel_irqchip_override) {
            /* only a preference: use the emulated GIC where HVF has none */
            hvf_kernel_irqchip = kernel_irqchip_default &&
                                 hvf_arch_irqchip_supported();
        }
    }

    ret = hvf_arch_vm_create(ms, (uint32_t)pa_range);
    if (ret == HV_DENIED) {
        error_report("Could not access HVF. Is the executable signed"
                     " with com.apple.security.hypervisor entitlement?");
        exit(1);
    }
    if (ret == HV_UNSUPPORTED) {
        /* The machine must not see it with the next accelerator */
        hvf_kernel_irqchip = false;
        return -ENOTSUP;
    }
    assert_hvf_ok(ret);

    as->gdbstub.sstep_flags = SSTEP_ENABLE | SSTEP_NOIRQ;

    QTAILQ_INIT(&s->hvf_sw_breakpoints);

    hvf_state = s;
    memory_listener_register(&hvf_memory_listener, &address_space_memory);

    return hvf_arch_init();
}

static void hvf_set_kernel_irqchip(Object *obj, int value,
                                   Error **errp)
{
    hvf_kernel_irqchip_override = true;

    switch (value) {
    case ON_OFF_SPLIT_ON:
#ifdef HOST_X86_64
        /* macOS 12 onwards exposes an HVF virtual APIC. */
        error_setg(errp, "HVF: kernel irqchip is not currently implemented for x86.");
        break;
#else
        hvf_kernel_irqchip = true;
        break;
#endif

    case ON_OFF_SPLIT_OFF:
        hvf_kernel_irqchip = false;
        break;

    case ON_OFF_SPLIT_SPLIT:
        error_setg(errp, "HVF: split irqchip is not supported on HVF.");
        break;

    default:
        g_assert_not_reached();
    }
}

static void hvf_prop_get_ipa_granule_size(Object *obj, Visitor *v,
                                          const char *name, void *opaque,
                                          Error **errp)
{
    uint32_t value = hvf_ipa_granule_size;

    visit_type_uint32(v, name, &value, errp);
}

static void hvf_prop_set_ipa_granule_size(Object *obj, Visitor *v,
                                          const char *name, void *opaque,
                                          Error **errp)
{
    uint32_t value;

    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    if (value & (value - 1)) {
        error_setg(errp, "ipa-granule-size must be a power of two.");
        return;
    }

    hvf_ipa_granule_size = value;
}

#ifdef __aarch64__
static bool hvf_get_tso(Object *obj, Error **errp)
{
    return hvf_tso_mode;
}

static void hvf_set_tso(Object *obj, bool value, Error **errp)
{
    hvf_tso_mode = value;
}
#endif

static void hvf_accel_class_init(ObjectClass *oc, const void *data)
{
    AccelClass *ac = ACCEL_CLASS(oc);
    ac->name = "HVF";
    ac->init_machine = hvf_accel_init;
    ac->allowed = &hvf_allowed;
    hvf_kernel_irqchip_override = false;
    hvf_kernel_irqchip = false;

    object_class_property_add_enum(oc, "kernel-irqchip", "on|off|split",
                                   &OnOffSplit_type_info, NULL,
                                   hvf_set_kernel_irqchip);
    object_class_property_set_description(oc, "kernel-irqchip",
        "Configure HVF irqchip");

    object_class_property_add(oc, "ipa-granule-size", "uint32",
                              &uint32_type_info,
                              hvf_prop_get_ipa_granule_size,
                              hvf_prop_set_ipa_granule_size,
                              NULL, NULL);
    object_class_property_set_description(oc, "ipa-granule-size",
        "Size of a single guest page");

#ifdef __aarch64__
    object_class_property_add_bool(oc, "tso", hvf_get_tso, hvf_set_tso);
    object_class_property_set_description(oc, "tso",
        "Set on/off to enable/disable total store ordering mode");
#endif
}

static const TypeInfo hvf_accel_type = {
    .name = TYPE_HVF_ACCEL,
    .parent = TYPE_ACCEL,
    .instance_size = sizeof(HVFState),
    .class_init = hvf_accel_class_init,
};

static void hvf_type_init(void)
{
    type_register_static(&hvf_accel_type);
}

type_init(hvf_type_init);
