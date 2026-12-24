/*
 * Hypervisor.framework entry points missing from the private iOS build
 *
 * iOS has no public Hypervisor.framework. UTM links a private rebuild of the
 * macOS 12 one, which lacks everything added later, and there
 * __builtin_available(macOS ...) is always true, so the version checks do not
 * keep QEMU away from the newer functions. Provide them here: features that
 * do not exist report HV_UNSUPPORTED, and the feature registers are read from
 * a scratch vCPU, as macOS 12 did.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"

#if !TARGET_OS_OSX
#include <dispatch/dispatch.h>
#include "system/hvf.h"
#include "system/hvf_int.h"

/* Callers os_release() the config, so it has to be a real object */
hv_vcpu_config_t hv_vcpu_config_create(void)
{
    return (hv_vcpu_config_t)dispatch_semaphore_create(0);
}

hv_return_t hv_vcpu_config_get_feature_reg(hv_vcpu_config_t config,
                                           hv_feature_reg_t feature_reg,
                                           uint64_t *value)
{
    static const struct {
        hv_feature_reg_t feature;
        hv_sys_reg_t sysreg;
    } map[] = {
        { HV_FEATURE_REG_ID_AA64DFR0_EL1, HV_SYS_REG_ID_AA64DFR0_EL1 },
        { HV_FEATURE_REG_ID_AA64DFR1_EL1, HV_SYS_REG_ID_AA64DFR1_EL1 },
        { HV_FEATURE_REG_ID_AA64ISAR0_EL1, HV_SYS_REG_ID_AA64ISAR0_EL1 },
        { HV_FEATURE_REG_ID_AA64ISAR1_EL1, HV_SYS_REG_ID_AA64ISAR1_EL1 },
        { HV_FEATURE_REG_ID_AA64MMFR0_EL1, HV_SYS_REG_ID_AA64MMFR0_EL1 },
        { HV_FEATURE_REG_ID_AA64MMFR1_EL1, HV_SYS_REG_ID_AA64MMFR1_EL1 },
        { HV_FEATURE_REG_ID_AA64MMFR2_EL1, HV_SYS_REG_ID_AA64MMFR2_EL1 },
        { HV_FEATURE_REG_ID_AA64PFR0_EL1, HV_SYS_REG_ID_AA64PFR0_EL1 },
        { HV_FEATURE_REG_ID_AA64PFR1_EL1, HV_SYS_REG_ID_AA64PFR1_EL1 },
    };
    hv_vcpu_t fd;
    hv_vcpu_exit_t *exit;
    hv_return_t ret;

    for (int i = 0; i < ARRAY_SIZE(map); i++) {
        if (map[i].feature == feature_reg) {
            ret = hv_vcpu_create(&fd, &exit, NULL);
            if (ret != HV_SUCCESS) {
                return ret;
            }
            ret = hv_vcpu_get_sys_reg(fd, map[i].sysreg, value);
            hv_vcpu_destroy(fd);
            return ret;
        }
    }
    return HV_UNSUPPORTED;
}

hv_return_t hv_vcpu_get_exec_time(hv_vcpu_t vcpu, uint64_t *time)
{
    *time = 0;
    return HV_SUCCESS;
}

hv_return_t hv_vcpu_set_trap_debug_exceptions(hv_vcpu_t vcpu, bool value)
{
    return value ? HV_UNSUPPORTED : HV_SUCCESS;
}

hv_return_t hv_vcpu_set_trap_debug_reg_accesses(hv_vcpu_t vcpu, bool value)
{
    return value ? HV_UNSUPPORTED : HV_SUCCESS;
}

hv_return_t hv_vm_config_get_el2_supported(bool *el2_supported)
{
    *el2_supported = false;
    return HV_SUCCESS;
}

#define HVF_UNSUPPORTED(decl) \
    decl { return HV_UNSUPPORTED; }

HVF_UNSUPPORTED(hv_return_t hv_vm_config_set_el2_enabled(
    hv_vm_config_t config, bool el2_enabled))

/* No SME */
HVF_UNSUPPORTED(hv_return_t hv_sme_config_get_max_svl_bytes(size_t *value))
HVF_UNSUPPORTED(hv_return_t hv_vcpu_get_sme_state(hv_vcpu_t vcpu,
    hv_vcpu_sme_state_t *sme_state))
HVF_UNSUPPORTED(hv_return_t hv_vcpu_set_sme_state(hv_vcpu_t vcpu,
    const hv_vcpu_sme_state_t *sme_state))
HVF_UNSUPPORTED(hv_return_t hv_vcpu_get_sme_z_reg(hv_vcpu_t vcpu,
    hv_sme_z_reg_t reg, uint8_t *value, size_t length))
HVF_UNSUPPORTED(hv_return_t hv_vcpu_set_sme_z_reg(hv_vcpu_t vcpu,
    hv_sme_z_reg_t reg, const uint8_t *value, size_t length))
HVF_UNSUPPORTED(hv_return_t hv_vcpu_get_sme_p_reg(hv_vcpu_t vcpu,
    hv_sme_p_reg_t reg, uint8_t *value, size_t length))
HVF_UNSUPPORTED(hv_return_t hv_vcpu_set_sme_p_reg(hv_vcpu_t vcpu,
    hv_sme_p_reg_t reg, const uint8_t *value, size_t length))
HVF_UNSUPPORTED(hv_return_t hv_vcpu_get_sme_za_reg(hv_vcpu_t vcpu,
    uint8_t *value, size_t length))
HVF_UNSUPPORTED(hv_return_t hv_vcpu_set_sme_za_reg(hv_vcpu_t vcpu,
    const uint8_t *value, size_t length))
HVF_UNSUPPORTED(hv_return_t hv_vcpu_get_sme_zt0_reg(hv_vcpu_t vcpu,
    hv_sme_zt0_uchar64_t *value))
HVF_UNSUPPORTED(hv_return_t hv_vcpu_set_sme_zt0_reg(hv_vcpu_t vcpu,
    const hv_sme_zt0_uchar64_t *value))

/* The in-kernel GIC is never created, see hvf_arch_irqchip_supported() */
HVF_UNSUPPORTED(hv_return_t hv_gic_create(hv_gic_config_t config))
HVF_UNSUPPORTED(hv_return_t hv_gic_config_set_distributor_base(
    hv_gic_config_t config, hv_ipa_t base))
HVF_UNSUPPORTED(hv_return_t hv_gic_config_set_redistributor_base(
    hv_gic_config_t config, hv_ipa_t base))
HVF_UNSUPPORTED(hv_return_t hv_gic_set_spi(uint32_t intid, bool level))
HVF_UNSUPPORTED(hv_return_t hv_gic_set_state(const void *data, size_t size))
HVF_UNSUPPORTED(hv_return_t hv_gic_state_get_size(hv_gic_state_t state,
                                                  size_t *size))
HVF_UNSUPPORTED(hv_return_t hv_gic_state_get_data(hv_gic_state_t state,
                                                  void *data))
HVF_UNSUPPORTED(hv_return_t hv_gic_get_distributor_reg(
    hv_gic_distributor_reg_t reg, uint64_t *value))
HVF_UNSUPPORTED(hv_return_t hv_gic_set_distributor_reg(
    hv_gic_distributor_reg_t reg, uint64_t value))
HVF_UNSUPPORTED(hv_return_t hv_gic_get_redistributor_reg(
    hv_vcpu_t vcpu, hv_gic_redistributor_reg_t reg, uint64_t *value))
HVF_UNSUPPORTED(hv_return_t hv_gic_set_redistributor_reg(
    hv_vcpu_t vcpu, hv_gic_redistributor_reg_t reg, uint64_t value))
HVF_UNSUPPORTED(hv_return_t hv_gic_get_icc_reg(
    hv_vcpu_t vcpu, hv_gic_icc_reg_t reg, uint64_t *value))
HVF_UNSUPPORTED(hv_return_t hv_gic_set_icc_reg(
    hv_vcpu_t vcpu, hv_gic_icc_reg_t reg, uint64_t value))
HVF_UNSUPPORTED(hv_return_t hv_gic_get_ich_reg(
    hv_vcpu_t vcpu, hv_gic_ich_reg_t reg, uint64_t *value))
HVF_UNSUPPORTED(hv_return_t hv_gic_set_ich_reg(
    hv_vcpu_t vcpu, hv_gic_ich_reg_t reg, uint64_t value))

hv_gic_config_t hv_gic_config_create(void)
{
    return NULL;
}

hv_gic_state_t hv_gic_state_create(void)
{
    return NULL;
}

#endif /* !TARGET_OS_OSX */
