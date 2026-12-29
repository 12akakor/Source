/*
 * Copyright 2019 Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 */


#include <KernelExport.h>

#include <arch/cpu.h>
#include <arm64_isa_level.h>
#include <boot/kernel_args.h>
#include <commpage.h>
#include <cpu.h>
#include <debug.h>
#include <elf.h>
#include <frame_buffer_console.h>
#include <lock.h>
#include <smp.h>
#include <util/AutoLock.h>

extern "C" {
#include <libfdt_env.h>
#include <fdt.h>
#include <libfdt.h>
}


// PSCI 0.2 and later (ARM DEN 0022)
#define PSCI_SYSTEM_OFF		0x84000008
#define PSCI_SYSTEM_RESET	0x84000009

// Amlogic's own call, not documented. The Android firmware of an S905X box
// (Beelink Mini MXIII II) makes it with argument 1 before SYSTEM_OFF.
#define MESON_POWER_OFF		0x82000042


extern "C" void _exception_vectors(void);

extern void* gFDT;


static uint32 sPsciConduit = 0;

// the debug syslog buffer, which the next start can read
static addr_t sSyslogStart = 0;
static addr_t sSyslogEnd = 0;


// CTR_EL0, read once: reading it traps to the hypervisor on some hosts.
// Bit 31 is RES1, so 0 means "not read yet".
static uint64 sCtrEl0 = 0;


static uint64
read_ctr_el0()
{
	if (sCtrEl0 == 0)
		sCtrEl0 = READ_SPECIALREG(CTR_EL0);
	return sCtrEl0;
}


status_t
arch_cpu_preboot_init_percpu(kernel_args *args, int curr_cpu)
{
	WRITE_SPECIALREG(VBAR_EL1, _exception_vectors);
	return B_OK;
}


status_t
arch_cpu_init_percpu(kernel_args *args, int curr_cpu)
{
	uint64_t tcr = READ_SPECIALREG(TCR_EL1);
	uint64_t mmfr1 = READ_SPECIALREG(ID_AA64MMFR1_EL1);

	uint64_t hafdbs = ID_AA64MMFR1_HAFDBS(mmfr1);
	if (hafdbs == ID_AA64MMFR1_HAFDBS_AF) {
		tcr |= (1UL << 39);
	}
	if (hafdbs == ID_AA64MMFR1_HAFDBS_AF_DBS) {
		tcr |= (1UL << 40) | (1UL << 39);
	}

	WRITE_SPECIALREG(TCR_EL1, tcr);

	gCPU[curr_cpu].arch.mpidr = READ_SPECIALREG(MPIDR_EL1);
	gCPU[curr_cpu].arch.midr = READ_SPECIALREG(MIDR_EL1);

	// Generic names, as older assemblers lack ISAR2 and ZFR0; unallocated
	// ID registers read as zero.
	arm64_id_regs idRegs;
	idRegs.isar0 = READ_SPECIALREG(S3_0_C0_C6_0);
	idRegs.isar1 = READ_SPECIALREG(S3_0_C0_C6_1);
	idRegs.isar2 = READ_SPECIALREG(S3_0_C0_C6_2);
	idRegs.mmfr2 = READ_SPECIALREG(S3_0_C0_C7_2);
	idRegs.pfr0 = READ_SPECIALREG(S3_0_C0_C4_0);
	idRegs.pfr1 = READ_SPECIALREG(S3_0_C0_C4_1);
	idRegs.zfr0 = READ_SPECIALREG(S3_0_C0_C4_4);
	gCPU[curr_cpu].arch.isa_level = arm64_isa_level(&idRegs);
	if (curr_cpu == 0) {
		dprintf("arm64: MIDR %#" B_PRIx32 " ISAR0 %#" B_PRIx64 " ISAR1 %#"
			B_PRIx64 " ISAR2 %#" B_PRIx64 " MMFR2 %#" B_PRIx64 " PFR0 %#"
			B_PRIx64 " PFR1 %#" B_PRIx64 " ZFR0 %#" B_PRIx64 " -> ARMv%"
			B_PRIu32 ".%" B_PRIu32 "-A\n", gCPU[curr_cpu].arch.midr,
			idRegs.isar0, idRegs.isar1, idRegs.isar2, idRegs.mmfr2, idRegs.pfr0,
			idRegs.pfr1, idRegs.zfr0, gCPU[curr_cpu].arch.isa_level >> 8,
			gCPU[curr_cpu].arch.isa_level & 0xff);
	}

	// The OS lock is set on cold reset and blocks the software step
	// exceptions used to single-step userland threads. Of MDSCR_EL1, only
	// SS is ours; leave what the firmware set.
	WRITE_SPECIALREG(OSLAR_EL1, 0);
	WRITE_SPECIALREG(MDSCR_EL1, READ_SPECIALREG(MDSCR_EL1) & ~DBG_MDSCR_SS);
	arm64_isb();
	gCPU[curr_cpu].arch.user_single_step = false;

	return 0;
}


status_t
arch_cpu_init(kernel_args *args)
{
	sPsciConduit = args->arch_args.psci_conduit;
	if (args->keep_debug_output_buffer) {
		sSyslogEnd = (addr_t)args->debug_output.Pointer() + args->debug_size;
		// its signature is in front of it
		sSyslogStart = ROUNDDOWN((addr_t)args->debug_output.Pointer(),
			B_PAGE_SIZE);
	}
	dprintf("arm64: CTR_EL0 %#" B_PRIx64 "\n", read_ctr_el0());

	for (uint32 i = 0; i < args->num_cpus; i++) {
		cpu_ent* cpu = &gCPU[i];

		cpu->topology_id[CPU_TOPOLOGY_PACKAGE] = 0;
		cpu->topology_id[CPU_TOPOLOGY_CORE] = i;
		cpu->topology_id[CPU_TOPOLOGY_SMT] = 0;
	}
	return B_OK;
}


status_t
arch_cpu_init_post_vm(kernel_args *args)
{
	return B_OK;
}


status_t
arch_cpu_init_post_modules(kernel_args *args)
{
	return B_OK;
}


/*!	Logs \a message and writes the syslog buffer from the caches to memory, so
	that it is still there after a restart.
*/
static void
log_to_memory(const char* message, uint32 function, uint32 result)
{
	// With interrupts off, the other CPUs may have been stopped while holding
	// a lock that dprintf() needs.
	void (*print)(const char*, ...)
		= are_interrupts_enabled() ? &dprintf : &kprintf_unfiltered;
	print("%s (%#" B_PRIx32 ", %#" B_PRIx32 ")\n", message, function, result);

	const addr_t lineSize = 4 << ((read_ctr_el0() >> 16) & 0xf);
	for (addr_t line = sSyslogStart; line < sSyslogEnd; line += lineSize)
		asm volatile("dc cvac, %0" : : "r" (line) : "memory");
	asm volatile("dsb sy" : : : "memory");
}


static void
firmware_call(uint32 function, uint64 argument)
{
	register uint64 x0 asm("x0") = function;
	register uint64 x1 asm("x1") = argument;
	register uint64 x2 asm("x2") = 0;
	register uint64 x3 asm("x3") = 0;

	// the SMC Calling Convention (ARM DEN 0028) lets a call change x0 to x17
#define FIRMWARE_CALL(instruction) \
	asm volatile(instruction " #0" \
		: "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3) : \
		: "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", \
			"x14", "x15", "x16", "x17", "memory")

	switch (sPsciConduit) {
		case 1:
			FIRMWARE_CALL("smc");
			break;
		case 2:
			FIRMWARE_CALL("hvc");
			break;
		default:
			break;
	}
#undef FIRMWARE_CALL

	log_to_memory("the firmware returned", function, x0);
}


/*!	Returns only if the firmware did not switch the machine off. */
static void
power_off()
{
	log_to_memory("power off: calling the firmware", PSCI_SYSTEM_OFF, 0);
	// what the user sees tells how far this gets
	frame_buffer_show_text("Stap 1: RenkuOS is gestopt");
	spin(5000000);
	frame_buffer_show_text("Stap 2: de box gaat nu uit");
	spin(5000000);

	if (gFDT != NULL && fdt_node_check_compatible(gFDT, 0, "amlogic,s905x") == 0)
		firmware_call(MESON_POWER_OFF, 1);
	firmware_call(PSCI_SYSTEM_OFF, 0);

	frame_buffer_show_text("Stap 3: de box weigert");
	spin(5000000);
}


struct power_off_rendezvous {
	uint32	stopped;
	uint32	returned;
};


static void
power_off_on_boot_cpu(void* _rendezvous, int cpu)
{
	power_off_rendezvous* rendezvous = (power_off_rendezvous*)_rendezvous;

	smp_cpu_rendezvous(&rendezvous->stopped);
	if (cpu == 0)
		power_off();

	// the other CPUs wait here, with interrupts off, while CPU 0 is in the
	// firmware
	smp_cpu_rendezvous(&rendezvous->returned);
}


status_t
arch_cpu_shutdown(bool reboot)
{
	// The firmware does not return if it did what was asked.
	if (reboot) {
		log_to_memory("restart: calling the firmware", PSCI_SYSTEM_RESET, 0);
		firmware_call(PSCI_SYSTEM_RESET, 0);
	} else if (!are_interrupts_enabled()) {
		// The kernel debugger: it has stopped the other CPUs, and can't move to
		// CPU 0.
		power_off();
	} else {
		// Some firmware may expect SYSTEM_OFF on the boot CPU, with the others
		// idle. The lock is there because two of these at once would wait for each
		// other forever.
		static mutex sLock = MUTEX_INITIALIZER("power off");
		MutexLocker locker(sLock);
		power_off_rendezvous rendezvous = {};
		call_all_cpus_sync(&power_off_on_boot_cpu, &rendezvous);
	}
	return B_ERROR;
}


void
arch_cpu_sync_icache(void *address, size_t len)
{
	uint64_t ctr_el0 = read_ctr_el0();

	uint64_t dcache_line_size = 4 << ((ctr_el0 >> 16) & 0xF);
	uint64_t addr = (uint64_t)address;
	uint64_t end = addr + len;

	// CTR_EL0.IDC: D-cache clean to PoU is not needed for I/D coherence
	if ((ctr_el0 & (1UL << 28)) == 0) {
		for (uint64_t address_dcache = ROUNDDOWN(addr, dcache_line_size);
			 address_dcache < end; address_dcache += dcache_line_size) {
			asm volatile ("dc cvau, %0" : : "r"(address_dcache) : "memory");
		}
	}

	asm("dsb ish");

	// CTR_EL0.DIC: I-cache invalidation to PoU is not needed
	if ((ctr_el0 & (1UL << 29)) == 0) {
		// Executable mappings are synchronized through the physical map, whose
		// virtual address can have a different I-cache index from the execution
		// address. Invalidate every alias in the inner-shareable domain. Another
		// CPU can have an aliasing VIPT I-cache even when this CPU uses PIPT.
		asm volatile("ic ialluis" : : : "memory");
		asm volatile("dsb ish" : : : "memory");
	}
	asm volatile("isb" : : : "memory");
}


void
arch_cpu_invalidate_tlb_range(intptr_t, addr_t start, addr_t end)
{
	arch_cpu_global_tlb_invalidate();
}


void
arch_cpu_invalidate_tlb_list(intptr_t, addr_t pages[], int num_pages)
{
	arch_cpu_global_tlb_invalidate();
}


void
arch_cpu_global_tlb_invalidate()
{
	asm(
		"dsb ishst\n"
		"tlbi vmalle1\n"
		"dsb ish\n"
		"isb\n"
	);
}


void
arch_cpu_user_tlb_invalidate(intptr_t)
{
	arch_cpu_global_tlb_invalidate();
}
