/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_INTERRUPT_CONTROLLER_INTC_GICV3_VIRT_PRIV_H_
#define ZEPHYR_DRIVERS_INTERRUPT_CONTROLLER_INTC_GICV3_VIRT_PRIV_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/arch/arm64/cpu.h>
#include <zephyr/kernel.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>
#include <zephyr/drivers/interrupt_controller/gicv3_virt.h>

#define GICV3_VIRT_PPI_COUNT          32U
#define GICV3_VIRT_DEFAULT_PRIORITY   0xa0U
#define GICV3_VIRT_IDLE_PRIORITY      0xffU
#define GICV3_VIRT_MAX_LRS            16U
#define GICV3_VIRT_MAX_APRS           4U

#define GICV3_VIRT_TYPER_NO1N         (UINT32_C(1) << 25U)
#define GICV3_VIRT_TYPER_A3V          (UINT32_C(1) << 24U)
#define GICV3_VIRT_TYPER_IDBITS       (9U << 19U)
#define GICV3_VIRT_TYPER_LINES        \
	(((GICV3_VIRT_MAX_INTID + 31U) / 32U) - 1U)
#define GICV3_VIRT_TYPER              \
	(GICV3_VIRT_TYPER_LINES | GICV3_VIRT_TYPER_NO1N | GICV3_VIRT_TYPER_A3V | \
	 GICV3_VIRT_TYPER_IDBITS)
#define GICV3_VIRT_IIDR               0x0000043bU
#define GICV3_VIRT_ID_BASE            0x0000ffd0U
#define GICV3_VIRT_ID_LAST            0x0000fffcU
#define GICV3_VIRT_ID_PIDR0_INDEX     4U
#define GICV3_VIRT_ID_PIDR2_INDEX     6U
#define GICV3_VIRT_ARCH_REVISION      3U
#define GICV3_VIRT_PIDR0_DIST         0x92U
#define GICV3_VIRT_PIDR0_REDIST       0x93U
/* GICD_CTLR.ARE in the Non-secure single-security-state view. */
#define GICV3_VIRT_DISTRIBUTOR_NS     (1U << 4U)
#define GICV3_VIRT_DISTRIBUTOR_ENABLE (1U << 1U)
#define GICV3_VIRT_REDIST_TYPER_LAST  BIT64(4)
#define GICV3_VIRT_REDIST_TYPER_AFFINITY_SHIFT 32U
#define GICV3_VIRT_ICC_SRE_DEFAULT \
	(ICC_SRE_ELx_SRE_BIT | ICC_SRE_ELx_DIB_BIT | ICC_SRE_ELx_DFB_BIT)

#define GICV3_VIRT_GICD_CTLR          0x0000U
#define GICV3_VIRT_GICD_TYPER         0x0004U
#define GICV3_VIRT_GICD_IIDR          0x0008U
#define GICV3_VIRT_GICD_TYPER2        0x000cU
#define GICV3_VIRT_GICD_STATUSR       0x0010U
#define GICV3_VIRT_GICD_IGROUPR       0x0080U
#define GICV3_VIRT_GICD_ISENABLER     0x0100U
#define GICV3_VIRT_GICD_ICENABLER     0x0180U
#define GICV3_VIRT_GICD_ISPENDR       0x0200U
#define GICV3_VIRT_GICD_ICPENDR       0x0280U
#define GICV3_VIRT_GICD_ISACTIVER     0x0300U
#define GICV3_VIRT_GICD_ICACTIVER     0x0380U
#define GICV3_VIRT_GICD_IPRIORITYR    0x0400U
#define GICV3_VIRT_GICD_ICFGR         0x0c00U
#define GICV3_VIRT_GICD_IGROUPMODR    0x0d00U

#define GICV3_VIRT_GICR_CTLR          0x0000U
#define GICV3_VIRT_GICR_IIDR          0x0004U
#define GICV3_VIRT_GICR_TYPER         0x0008U
#define GICV3_VIRT_GICR_STATUSR       0x0010U
#define GICV3_VIRT_GICR_WAKER         0x0014U
#define GICV3_VIRT_GICR_PWRR          0x0024U
#define GICV3_VIRT_GICR_PROPBASER     0x0070U
#define GICV3_VIRT_GICR_PENDBASER     0x0078U

#define GICV3_VIRT_MAX_SPI_COUNT \
	(GICV3_VIRT_MAX_INTID - GICV3_VIRT_SPI_BASE)
#define GICV3_VIRT_MAX_ASSIGNED_SPI_COUNT \
	(GICV3_VIRT_MAX_ASSIGNED_INTID - GICV3_VIRT_SPI_BASE)
#define GICV3_VIRT_MAX_SPI_WORDS \
	((GICV3_VIRT_MAX_SPI_COUNT + 31U) / 32U)
/* Word 0 holds the private bank (SGIs/PPIs); words 1..N hold SPIs. */
#define GICV3_VIRT_IRQ_WORDS \
	((size_t)GICV3_VIRT_MAX_SPI_WORDS + 1U)

struct gicv3_cpuif_state {
	uint64_t icc_sre_el1;
	uint64_t icc_ctlr_el1;
	uint64_t ich_hcr_el2;
	uint64_t ich_vmcr_el2;
	uint64_t ich_misr_el2;
	uint64_t ich_ap0r_el2[GICV3_VIRT_MAX_APRS];
	uint64_t ich_ap1r_el2[GICV3_VIRT_MAX_APRS];
	uint64_t ich_lr_el2[GICV3_VIRT_MAX_LRS];
	uint64_t loaded_lr_el2[GICV3_VIRT_MAX_LRS];
	uint32_t lr_hw_gen[GICV3_VIRT_MAX_LRS];
	uint32_t level_lrs;
	/* Active-only entries restored from ISACTIVER, never acknowledged by the Guest. */
	uint32_t restored_lrs;
	uint32_t cancelled_ppis;
	uint32_t maintenance_irq;
	uint8_t lr_count;
	uint8_t apr_count;
	uint8_t pre_bits;
	uint8_t prio_mask;
	bool resident;
	uint32_t resident_cpu;
	uint64_t resident_mpidr;
	uintptr_t host_cookie;
};

struct gicv3_host_state {
	uint64_t icc_sre_el1;
	uint64_t icc_sre_el2;
	uint64_t icc_ctlr_el1;
	uint64_t icc_pmr_el1;
	uint64_t ich_hcr_el2;
	uint64_t ich_vmcr_el2;
	uint64_t ich_ap0r_el2[GICV3_VIRT_MAX_APRS];
	uint64_t ich_ap1r_el2[GICV3_VIRT_MAX_APRS];
	uint64_t ich_lr_el2[GICV3_VIRT_MAX_LRS];
	uint8_t lr_count;
	uint8_t apr_count;
};

struct gicv3_irq_bank {
	uint32_t enable;
	uint32_t pending;
	uint32_t level;
	uint32_t active;
	uint32_t config[2];
	uint8_t priority[32];
};

struct __may_alias gicv3_cpu_state {
	uint32_t gicr_ctlr;
	uint32_t gicr_waker;
	struct gicv3_irq_bank private;
	uint64_t affinity;
	struct gicv3_cpuif_state cpuif;
};

struct gicv3_phys_saved {
	uint32_t intid;
	uint32_t group;
	uint32_t groupmod;
	uint32_t icfgr;
	uint64_t route;
	uint8_t priority;
	bool enabled;
	bool valid;
};

struct __may_alias gicv3_state {
	uint32_t gicd_ctlr;
	uint32_t spi_owned[GICV3_VIRT_MAX_SPI_WORDS];
	uint32_t vspi_mask[GICV3_VIRT_MAX_SPI_WORDS];
	uint32_t spi_enable[GICV3_VIRT_MAX_SPI_WORDS];
	uint32_t spi_pending[GICV3_VIRT_MAX_SPI_WORDS];
	uint32_t spi_level[GICV3_VIRT_MAX_SPI_WORDS];
	uint32_t spi_active[GICV3_VIRT_MAX_SPI_WORDS];
	uint32_t spi_phys_active[GICV3_VIRT_MAX_SPI_WORDS];
	uint32_t spi_hw_gen[GICV3_VIRT_MAX_INTID];
	uint64_t spi_route[GICV3_VIRT_MAX_INTID];
	uint8_t spi_priority[GICV3_VIRT_MAX_INTID];
	uint8_t spi_config[GICV3_VIRT_MAX_INTID];
	uint8_t spi_init_priority[GICV3_VIRT_MAX_INTID];
	uint64_t phys_affinity[GICV3_VIRT_MAX_VCPUS];
	struct gicv3_phys_saved phys_saved[GICV3_VIRT_MAX_OWNED_SPIS];
	size_t phys_saved_count;
	struct gicv3_virt_cpu_state *cpus;
	size_t cpu_count;
	gicv3_virt_route_cb_t route_cb;
	void *route_user_data;
	uint8_t boot_cpu;
	uint8_t prio_mask;
	int32_t sync_owner;
	uint64_t deliverable_irqs;
	bool physical;
	bool lifecycle;
	bool configured;
	struct k_spinlock lock;
};

static inline struct gicv3_state *
gicv3_data(struct gicv3_virt_state *gic)
{
	return (struct gicv3_state *)gic->opaque;
}

static inline struct gicv3_cpu_state *gicv3_cpu_data(const struct gicv3_state *gic,
						  uint32_t cpu)
{
	return (struct gicv3_cpu_state *)gic->cpus[cpu].opaque;
}

static inline struct gicv3_host_state *
gicv3_cpuif_host_data(struct gicv3_virt_cpuif_host_state *host)
{
	return (struct gicv3_host_state *)host->opaque;
}

static inline const struct gicv3_host_state *
gicv3_cpuif_host_data_const(
	const struct gicv3_virt_cpuif_host_state *host)
{
	return (const struct gicv3_host_state *)host->opaque;
}

static inline uint32_t gicv3_bit32(uint32_t bit)
{
	return UINT32_C(1) << bit;
}

static inline size_t gicv3_spi_word(uint32_t intid)
{
	return ((size_t)intid - (size_t)GICV3_VIRT_SPI_BASE) / (size_t)32U;
}

static inline uint32_t gicv3_spi_mask(uint32_t intid)
{
	return UINT32_C(1) << ((intid - GICV3_VIRT_SPI_BASE) % 32U);
}

static inline bool gicv3_intid_is_spi(uint32_t intid)
{
	return (intid >= GICV3_VIRT_SPI_BASE) &&
	       (intid < GICV3_VIRT_MAX_ASSIGNED_INTID);
}

static inline bool gicv3_spi_owned(const struct gicv3_state *gic, uint32_t intid)
{
	return gicv3_intid_is_spi(intid) &&
	       ((gic->spi_owned[gicv3_spi_word(intid)] & gicv3_spi_mask(intid)) != 0U);
}

static inline bool gicv3_spi_virtual(const struct gicv3_state *gic, uint32_t intid)
{
	return gicv3_intid_is_spi(intid) &&
	       ((gic->vspi_mask[gicv3_spi_word(intid)] & gicv3_spi_mask(intid)) != 0U);
}

static inline bool gicv3_spi_accessible(const struct gicv3_state *gic, uint32_t intid)
{
	return gicv3_spi_owned(gic, intid) || gicv3_spi_virtual(gic, intid);
}

static inline bool gicv3_spi_is_edge(const struct gicv3_state *gic, uint32_t intid)
{
	return gicv3_intid_is_spi(intid) &&
	       (((uint32_t)gic->spi_config[intid] & 0x2U) != 0U);
}

static inline uint32_t gicv3_lr_vintid(uint64_t lr)
{
	uint64_t vintid = FIELD_GET(ICH_LR_EL2_VINTID_MASK, lr);

	return (uint32_t)vintid;
}

static inline bool gicv3_lr_matches_irq(uint64_t lr, uint32_t irq)
{
	return ((lr & ICH_LR_EL2_STATE_MASK) != 0ULL) &&
	       (gicv3_lr_vintid(lr) == irq);
}

static inline bool gicv3_irq_is_deliverable(const struct gicv3_state *gic,
					    uint32_t irq)
{
	return (irq < GICV3_VIRT_PPI_COUNT) &&
	       ((gic->deliverable_irqs & BIT64(irq)) != 0ULL);
}

static inline uint32_t gicv3_deliverable_bank_mask(const struct gicv3_state *gic)
{
	return (uint32_t)gic->deliverable_irqs;
}

static inline uint32_t gicv3_deliverable_icfgr_mask(const struct gicv3_state *gic,
						    size_t index)
{
	uint64_t shifted = gic->deliverable_irqs >> (index * (size_t)16U);
	uint32_t deliverable = (uint32_t)shifted & 0xffffU;
	uint32_t mask = 0U;

	for (uint32_t bit = 0U; bit < 16U; bit++) {
		if ((deliverable & gicv3_bit32(bit)) != 0U) {
			mask |= 0x3U << (bit * 2U);
		}
	}
	return mask;
}

uint64_t gicv3_access_mask(size_t size);
bool gicv3_mmio_access_size_valid(size_t size);
bool gicv3_reg_word(uint32_t offset, uint32_t base, size_t count,
		       size_t size, size_t *index);
bool gicv3_priority_read(const uint8_t *priority, size_t count,
			    uint32_t offset, size_t size, uint64_t *value);
bool gicv3_priority_write(uint8_t *priority, size_t count,
			  uint32_t offset, size_t size, uint64_t value,
			  uint8_t prio_mask);
bool gicv3_id_read(uint32_t offset, uint8_t pidr0, uint64_t *value);

int gicv3_irq_is_active_locked(
	const struct gicv3_state *gic, uint32_t cpu, uint32_t irq, bool *active);
bool gicv3_any_resident(const struct gicv3_state *gic);
bool gicv3_promote_pending_lr_locked(struct gicv3_state *gic, uint32_t cpu,
				     uint32_t irq);
uint32_t gicv3_promote_pending_word_locked(struct gicv3_state *gic, uint32_t cpu,
					   uint32_t base_irq, uint32_t mask);
void gicv3_unqueue_pending_lr_locked(struct gicv3_state *gic, uint32_t cpu,
				     uint32_t irq);
void gicv3_unqueue_pending_word_locked(struct gicv3_state *gic, uint32_t cpu,
				       uint32_t base_irq, uint32_t mask);
void gicv3_unqueue_cpu_pending_locked(struct gicv3_state *gic, uint32_t cpu);
void gicv3_clear_pending_locked(struct gicv3_state *gic, uint32_t cpu, uint32_t irq);
void gicv3_clear_pending_word_locked(struct gicv3_state *gic, uint32_t cpu,
				     uint32_t base_irq, uint32_t mask);
void gicv3_clear_active_word_locked(struct gicv3_state *gic, uint32_t cpu,
				    uint32_t base_irq, uint32_t mask);
int gicv3_cpuif_state_init(struct gicv3_cpuif_state *state,
			     uint32_t maintenance_irq);
/**
 * @brief Check whether a vCPU holds a pending list register for an interrupt.
 *
 * The caller must hold the owning vGIC lock.  A resident vCPU keeps the
 * authoritative list registers in hardware, so a vCPU resident on the current
 * PE is inspected through the live registers.  A vCPU resident on another PE
 * cannot be inspected: its shadow copy is only a load-time snapshot and may
 * already have been completed by the Guest.
 *
 * @param state CPU interface state of the vCPU to inspect.
 * @param intid Virtual interrupt identifier to look for.
 *
 * @retval true A list register holds a pending delivery of @p intid.
 * @retval false No pending delivery is observable.
 */
bool gicv3_cpuif_irq_is_pending_lr(const struct gicv3_cpuif_state *state,
				   uint32_t intid);

/** Read a live ICH_LRn_EL2 register of the current PE. */
uint64_t gicv3_virt_cpuif_lr_read(size_t index);

/**
 * @brief Report whether a CPU interface holds an active delivery of an INTID.
 *
 * A resident local vCPU is inspected through its live ICH_LRn_EL2 registers;
 * an idle vCPU through its saved copy.
 *
 * @retval 0 The state was read and stored in @p active.
 * @retval -EINVAL NULL argument.
 * @retval -EBUSY The vCPU is resident on another PE, whose list registers
 *                cannot be read from here.
 */
int gicv3_cpuif_irq_is_active_lr(const struct gicv3_cpuif_state *state,
				 uint32_t intid, bool *active);

void gicv3_spi_physical_sync_locked(struct gicv3_state *gic);
void gicv3_spi_physical_disable_all_locked(struct gicv3_state *gic);
void gicv3_spi_physical_deactivate_locked(struct gicv3_state *gic,
					  uint32_t intid);
void gicv3_spi_physical_configure_locked(struct gicv3_state *gic, uint32_t intid);
void gicv3_spi_physical_write_bits_locked(const struct gicv3_state *gic,
					  size_t word, uint32_t offset,
					  uint32_t mask);
uint32_t gicv3_spi_physical_read_bits_locked(const struct gicv3_state *gic,
					     size_t word, uint32_t offset);
#if defined(CONFIG_GIC_V3_VIRT_TEST_HOOKS)
/**
 * @brief Observe a physical distributor write.
 *
 * The default weak implementation does nothing.  Tests provide a strong
 * definition to verify which distributor registers a path touches.
 *
 * @param offset Distributor register offset from GIC_DIST_BASE.
 * @param value Value written to the register.
 */
void gicv3_dist_write_hook(uint32_t offset, uint32_t value);

/**
 * @brief Test hook: mark a vCPU as resident on a different PE.
 *
 * Production builds never call this. Tests use it to exercise the
 * cross-PE visibility rules without a second physical CPU.
 *
 * @param gic Virtual GIC instance.
 * @param cpu vCPU index.
 * @param resident Whether the vCPU is resident.
 * @param mpidr MPIDR of the PE that owns it.
 */
void gicv3_virt_test_set_residency(struct gicv3_virt_state *gic, uint32_t cpu,
				   bool resident, uint64_t mpidr);

#endif /* CONFIG_GIC_V3_VIRT_TEST_HOOKS */
int32_t gicv3_affinity_to_vcpu_locked(const struct gicv3_state *gic,
				      uint64_t route);
uint64_t gicv3_affinity_to_irouter(uint64_t affinity);
uint64_t gicv3_irouter_to_affinity(uint64_t route);

#endif /* ZEPHYR_DRIVERS_INTERRUPT_CONTROLLER_INTC_GICV3_VIRT_PRIV_H_ */
