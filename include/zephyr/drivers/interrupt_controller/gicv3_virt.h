/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_INTERRUPT_CONTROLLER_GICV3_VIRT_H_
#define ZEPHYR_INCLUDE_DRIVERS_INTERRUPT_CONTROLLER_GICV3_VIRT_H_

/**
 * @file
 * @brief Internal GICv3 virtualization interface
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */

#define GICV3_VIRT_GICD_SIZE          0x00010000U
#define GICV3_VIRT_GICR_FRAME_SIZE    0x00020000U
#define GICV3_VIRT_GICR_SGI_BASE      0x00010000U
#define GICV3_VIRT_SPI_BASE           32U
#define GICV3_VIRT_IRQ_COUNT          64U
#define GICV3_VIRT_MAX_INTID          1024U
#define GICV3_VIRT_MAX_ASSIGNED_INTID 1020U
#define GICV3_VIRT_VIRTUAL_SPI_MAX    64U
#define GICV3_VIRT_MAX_OWNED_SPIS     64U
#define GICV3_VIRT_MAX_VCPUS          64U

/* The concrete layout remains private to the driver. */
#define GICV3_VIRT_STATE_STORAGE_WORDS      2560U
#define GICV3_VIRT_CPU_STORAGE_WORDS        128U
#define GICV3_VIRT_CPUIF_HOST_STORAGE_WORDS 32U

struct gicv3_virt_state {
	uint64_t opaque[GICV3_VIRT_STATE_STORAGE_WORDS];
};

struct gicv3_virt_cpu_state {
	uint64_t opaque[GICV3_VIRT_CPU_STORAGE_WORDS];
};

struct gicv3_virt_cpuif_host_state {
	uint64_t opaque[GICV3_VIRT_CPUIF_HOST_STORAGE_WORDS];
};

/**
 * @brief One physical SPI assigned directly to a VM.
 *
 * Direct SPIs use vINTID == pINTID.  The guest irq is retained for validation
 * and diagnostics; the runtime path uses the physical number for both sides.
 */
struct gicv3_virt_spi_owner {
	uint32_t host_irq;
	uint32_t guest_irq;
	uint8_t priority;
};

/** One guest-only virtual SPI. */
struct gicv3_virt_vspi {
	uint32_t intid;
	uint8_t priority;
};

/** Callback notified when an owned physical SPI's Guest route changes. */
typedef void (*gicv3_virt_route_cb_t)(uint32_t intid, uint32_t vcpu,
				      void *user_data);

/** Static ownership configuration for one VM vGIC. */
struct gicv3_virt_config {
	/** Physical SPIs assigned to this VM. */
	const struct gicv3_virt_spi_owner *spis;
	size_t spi_count;
	/** Guest-only virtual SPIs. */
	const struct gicv3_virt_vspi *vspis;
	size_t vspi_count;
	/** Physical MPIDR affinity of each vCPU, indexed by vCPU. */
	const uint64_t *phys_affinities;
	size_t affinity_count;
	/** Program the physical distributor for owned SPIs. */
	bool apply_physical;
	/** Optional callback invoked when a physical SPI route changes. */
	gicv3_virt_route_cb_t route_cb;
	/** Opaque context pointer passed to @p route_cb. */
	void *user_data;
};

/*
 * The caller runs the Guest with HCR_EL2.IMO and HCR_EL2.FMO set, so Guest
 * writes to ICC_SGI0R_EL1, ICC_SGI1R_EL1 and ICC_ASGI1R_EL1 trap to EL2
 * instead of reaching the physical GIC. Standalone gicv3_virt_init() keeps
 * ICH_HCR_EL2.TC clear; gicv3_virt_configure() enables TC to trap common CPU
 * interface registers.
 *
 * Each affinity uses the MPIDR_EL1 field layout: Aff3 in bits [39:32] and
 * Aff2 to Aff0 in bits [23:0]. Other bits must be zero.
 */
int gicv3_virt_init(struct gicv3_virt_state *gic,
		       struct gicv3_virt_cpu_state *cpus, size_t cpu_count,
		       const uint64_t *affinities, uint32_t maintenance_irq,
		       uint64_t deliverable_irqs);

/**
 * @brief Replace the default ownership with explicit physical and virtual SPIs.
 *
 * The default state after gicv3_virt_init() enables the first 32 virtual
 * SPIs in vspi_mask and owns no physical SPIs (physical is false), so
 * standalone driver users keep virtual SPI coverage.  A ZVisor VM always
 * calls this function with the generated assignment before it starts, which
 * replaces that default, assigns the physical SPIs and also enables
 * ICH_HCR_EL2.TC common CPU interface register trapping.
 *
 * @param gic Virtual GIC instance to configure.
 * @param config Static SPI ownership, virtual SPI and affinity table.
 * @param boot_cpu Boot vCPU index receiving initial SPI routes.
 *
 * @retval 0 Ownership configuration succeeded.
 * @retval -EINVAL Invalid configuration, INTID or vCPU affinity.
 * @retval -ENOTSUP A physical affinity uses Aff0 >= 16, unreachable by Host IPIs.
 * @retval -EBUSY A vCPU is resident or synchronizing MMIO.
 */
int gicv3_virt_configure(struct gicv3_virt_state *gic,
			 const struct gicv3_virt_config *config,
			 uint32_t boot_cpu);

int gicv3_virt_start(struct gicv3_virt_state *gic);
int gicv3_virt_stop(struct gicv3_virt_state *gic);
int gicv3_virt_destroy(struct gicv3_virt_state *gic);
int gicv3_virt_reset(struct gicv3_virt_state *gic);
int gicv3_virt_cpu_reset(struct gicv3_virt_state *gic, uint32_t cpu);

/** Claim a quiescent MMIO view; retry -EAGAIN after notifying resident CPUs. */
int gicv3_virt_sync_begin(struct gicv3_virt_state *gic, uint32_t cpu);
void gicv3_virt_sync_end(struct gicv3_virt_state *gic, uint32_t cpu);
uint64_t gicv3_virt_send_sgi(struct gicv3_virt_state *gic, uint32_t source,
			       uint64_t value);

int gicv3_virt_cpuif_load(
	struct gicv3_virt_state *gic, uint32_t cpu,
	struct gicv3_virt_cpuif_host_state *host);
int gicv3_virt_cpuif_save(
	struct gicv3_virt_state *gic, uint32_t cpu,
	const struct gicv3_virt_cpuif_host_state *host,
	uint32_t *cleared_ppis);
int gicv3_virt_cpuif_save_released(
	struct gicv3_virt_state *gic, uint32_t cpu,
	const struct gicv3_virt_cpuif_host_state *host,
	uint32_t *cleared_ppis, uint64_t *released_spis);

void gicv3_virt_set_ppi_pending(struct gicv3_virt_state *gic,
				    uint32_t cpu, uint32_t irq);

/**
 * @brief Report whether an interrupt is active for a vCPU.
 *
 * ICH_LRn_EL2 is banked per PE. A vCPU resident on the local PE is read
 * through its live list registers; an idle vCPU through its saved copy. A
 * vCPU resident on another PE cannot be observed from here, because ARMv8
 * provides no cross-PE access to those registers.
 *
 * @param gic Virtual GIC instance to inspect.
 * @param cpu vCPU index whose interface and private state are checked.
 * @param intid Virtual interrupt ID to query.
 * @param active Destination for the observed active state.
 *
 * @retval 0 The state was read and stored in @p active.
 * @retval -EINVAL NULL argument or out-of-range CPU or INTID.
 * @retval -EBUSY The vCPU is resident on another PE.
 */
int gicv3_virt_irq_is_active(struct gicv3_virt_state *gic,
			     uint32_t cpu, uint32_t intid, bool *active);

/**
 * @brief Check whether a vCPU has a virtual interrupt waiting for delivery.
 *
 * The caller uses this before parking a vCPU in a Guest idle state: an
 * interrupt that is already pending in a list register or in the virtual
 * distributor must not be missed while the vCPU sleeps.
 *
 * @note This inspects the software shadow state. A vCPU that is currently
 * resident may have hardware list registers that are newer than the shadow;
 * call gicv3_virt_cpuif_save() before querying such a vCPU.
 *
 * @param gic Virtual GIC instance to inspect.
 * @param cpu vCPU index whose interface and private state are checked.
 *
 * @retval true A deliverable interrupt is pending for @p cpu.
 * @retval false No interrupt is pending, or the vCPU cannot receive one.
 */
bool gicv3_virt_cpu_has_pending(struct gicv3_virt_state *gic, uint32_t cpu);

int gicv3_virt_irq_set_level(struct gicv3_virt_state *gic,
			      uint32_t irq, bool asserted);

/**
 * @brief Latch one pending instance of a virtual SPI.
 *
 * The interrupt becomes pending as through a GICD_ISPENDR write, whatever
 * trigger mode the Guest has programmed in GICD_ICFGR. The pending state
 * survives a later GICD_ICFGR write and stays latched while the SPI is
 * disabled, so an edge raised before the Guest configures the SPI is
 * delivered once the Guest enables it. An instance that is already pending
 * in a list register absorbs the new one.
 *
 * @param gic Virtual GIC instance owning the virtual SPI.
 * @param irq Virtual SPI identifier.
 *
 * @retval 0 The SPI is pending.
 * @retval -EINVAL NULL @p gic, or @p irq is not a virtual SPI of @p gic.
 */
int gicv3_virt_irq_set_pending(struct gicv3_virt_state *gic, uint32_t irq);

/**
 * @brief Set or clear the level state of a private interrupt.
 *
 * A level-sensitive PPI remains pending while its level input is asserted.
 * Clearing the level drops the level-backed pending instances that are queued
 * in the vCPU list registers without converting them into software pending.
 *
 * @param gic Virtual GIC instance owning the private interrupt.
 * @param cpu vCPU index whose banked private interrupt state is updated.
 * @param irq Private interrupt identifier in the range 0..31.
 * @param asserted True to assert the level input, false to deassert it.
 *
 * @retval 0 The level state was updated.
 * @retval -EINVAL The vCPU, INTID or deliverable mask is invalid.
 */
int gicv3_virt_set_ppi_level(struct gicv3_virt_state *gic, uint32_t cpu,
			     uint32_t irq, bool asserted);

/**
 * @brief Clear a software-pending private interrupt.
 *
 * The level input is left untouched, so an asserted level reasserts the
 * interrupt while a software-pending instance is removed from the shadow bank
 * and from any queued list register.
 *
 * @param gic Virtual GIC instance owning the private interrupt.
 * @param cpu vCPU index whose banked private interrupt state is updated.
 * @param irq Private interrupt identifier in the range 0..31.
 */
void gicv3_virt_clear_ppi_pending(struct gicv3_virt_state *gic, uint32_t cpu,
				  uint32_t irq);

/** True when @p intid is a physical SPI owned by this VM. */
bool gicv3_virt_irq_owned(struct gicv3_virt_state *gic, uint32_t intid);

/** Return the vCPU currently selected by the Guest IROUTER, or -1. */
int gicv3_virt_irq_vcpu(struct gicv3_virt_state *gic, uint32_t intid);

/**
 * @brief Decide whether an enabled physical SPI changes its route.
 *
 * Runs with the physical distributor lock held, so it must not block or call
 * back into the GIC driver.
 *
 * @param intid Physical SPI identifier.
 * @param route Current GICD_IROUTER<n> value, including the IRM bit.
 * @param user_data Caller context.
 *
 * @retval true Route @p intid to the requested PE.
 * @retval false Leave the route unchanged.
 */
typedef bool (*gicv3_virt_spi_select_t)(uint32_t intid, uint64_t route,
					void *user_data);

/**
 * @brief Route enabled physical SPIs to one PE.
 *
 * Visits every implemented SPI below INTID 1020 that is enabled in the
 * physical distributor and routes it to @p affinity when @p select accepts
 * it. Each selected SPI is disabled while its route changes so a pending
 * assertion is delivered to the new PE once it is enabled again. Extended
 * SPIs and LPIs are not visited.
 *
 * @param affinity MPIDR affinity of the target PE.
 * @param select Route filter.
 * @param user_data Opaque argument passed to @p select.
 *
 * @return Number of SPIs whose route changed.
 */
size_t gicv3_virt_spi_route_enabled(uint64_t affinity,
				    gicv3_virt_spi_select_t select,
				    void *user_data);

/**
 * @brief Record a physical SPI acknowledged by the Host IRQ path.
 *
 * The Host has already performed the priority drop.  The interrupt remains
 * physically active until the target Guest performs its EOI.
 *
 * @param gic Virtual GIC instance owning the physical SPI.
 * @param intid Physical interrupt identifier acknowledged by the Host.
 * @param vcpu Target vCPU index selected by the VM route.
 *
 * @retval 0 The interrupt was accepted and queued for the target vCPU.
 * @retval -EINVAL The INTID is not owned by this VM, or @p vcpu is not the
 *         current route target.
 * @retval -EAGAIN The VM vGIC lifecycle is stopped.
 */
int gicv3_virt_phy_irq_enter(struct gicv3_virt_state *gic, uint32_t intid,
			     uint32_t vcpu);

/**
 * @brief Record a physical SPI acknowledged against its current VM route.
 *
 * The Host acknowledges the physical interrupt and drops its priority, while
 * the target Guest completes the physical deactivation.  Resolving the route
 * and recording the acknowledgment under the same lock keeps a concurrent
 * Guest IROUTER update from queuing the delivery on the previous vCPU.
 *
 * @param gic Virtual GIC instance owning the physical SPI.
 * @param intid Physical interrupt identifier acknowledged by the Host.
 * @param target_vcpu Receives the vCPU selected by the current VM route.
 *
 * @retval 0 The interrupt was accepted and queued for @p target_vcpu.
 * @retval -EINVAL The INTID is not owned or the route selects no vCPU.
 * @retval -EAGAIN The VM vGIC lifecycle is stopped.
 */
int gicv3_virt_phy_irq_enter_routed(struct gicv3_virt_state *gic,
				    uint32_t intid, uint32_t *target_vcpu);

bool gicv3_virt_gicd_mmio_read(struct gicv3_virt_state *gic,
				  uint32_t offset, size_t size,
				  uint64_t *value);
bool gicv3_virt_gicd_mmio_write(struct gicv3_virt_state *gic,
				   uint32_t offset, size_t size,
				   uint64_t value);
/** Emulated common CPU-interface register trapped by ICH_HCR_EL2.TC. */
enum gicv3_virt_sysreg {
	GICV3_VIRT_SYSREG_ICC_SRE,
	GICV3_VIRT_SYSREG_ICC_CTLR,
	GICV3_VIRT_SYSREG_ICC_PMR,
	GICV3_VIRT_SYSREG_ICC_RPR,
	GICV3_VIRT_SYSREG_ICC_BPR0,
	GICV3_VIRT_SYSREG_ICC_BPR1,
	GICV3_VIRT_SYSREG_ICC_IGRPEN0,
	GICV3_VIRT_SYSREG_ICC_IGRPEN1,
	GICV3_VIRT_SYSREG_ICC_AP0R0,
	GICV3_VIRT_SYSREG_ICC_AP0R1,
	GICV3_VIRT_SYSREG_ICC_AP0R2,
	GICV3_VIRT_SYSREG_ICC_AP0R3,
	GICV3_VIRT_SYSREG_ICC_AP1R0,
	GICV3_VIRT_SYSREG_ICC_AP1R1,
	GICV3_VIRT_SYSREG_ICC_AP1R2,
	GICV3_VIRT_SYSREG_ICC_AP1R3,
	GICV3_VIRT_SYSREG_ICC_DIR,
};

/**
 * @brief Read an emulated common CPU-interface register.
 *
 * The value comes from the shadow CPU-interface state.  A resident vCPU keeps
 * the authoritative values in hardware, so it must be saved before reading.
 *
 * @param gic Virtual GIC instance.
 * @param cpu vCPU whose CPU-interface state is read.
 * @param reg Register to read.
 * @param value Receives the shadow register value.
 *
 * @retval 0 The read succeeded.
 * @retval -EINVAL Invalid instance, vCPU or register.
 * @retval -EBUSY The vCPU is resident, so the shadow copy is stale.
 */
int gicv3_virt_sysreg_read(struct gicv3_virt_state *gic, uint32_t cpu,
			    enum gicv3_virt_sysreg reg, uint64_t *value);

/**
 * @brief Emulate a write to a common CPU-interface register.
 *
 * @param gic Virtual GIC instance.
 * @param cpu vCPU whose CPU-interface state is written.
 * @param reg Register to write.
 * @param value Value to write.
 *
 * @retval 0 The write was accepted.
 * @retval -EINVAL Invalid instance, vCPU or register.
 * @retval -EBUSY The vCPU is resident, so a shadow write would be lost when
 *         the live hardware state is saved.
 */
int gicv3_virt_sysreg_write(struct gicv3_virt_state *gic, uint32_t cpu,
			     enum gicv3_virt_sysreg reg, uint64_t value);

bool gicv3_virt_gicr_mmio_read(struct gicv3_virt_state *gic,
				  uint32_t offset, size_t size,
				  uint64_t *value);
bool gicv3_virt_gicr_mmio_write(struct gicv3_virt_state *gic,
				   uint32_t offset, size_t size,
				   uint64_t value,
				   uint32_t *cleared_ppis);

/** @endcond */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_INTERRUPT_CONTROLLER_GICV3_VIRT_H_ */
