/*
 * Minimal QNX 8.0 startup for QEMU's "virt" machine (aarch64, GICv2, PL011).
 *
 * Adapted from the Raspberry Pi 5 BSP startup, main.c and board_smp.c:
 *   Copyright (c) 2020,2022,2024-2025 BlackBerry Limited.
 *   Licensed under the Apache License, Version 2.0.
 * Modifications for QEMU virt: silicon-witness contributors, 2026, Apache-2.0.
 *
 * Written for silicon-witness so its aarch64 build can be exercised without
 * the startup-qemu-virt package. Fixed memory map, as QEMU documents it:
 *   GICD 0x08000000  GICC 0x08010000  PL011 0x09000000 (24 MHz)  RAM 0x40000000
 * Run with: -machine virt-7.2 -cpu cortex-a57 -m 1G -smp 4
 *   -smp 1 fails: a one-CPU GIC reads its CPU-target registers as zero.
 *   -cpu cortex-a76 hangs in init_cpuinfo (errata set-up, not investigated).
 */
#include <startup.h>
#include <arm/pl011.h>
#include <aarch64/psci.h>

#define VIRT_GICD      0x08000000UL
#define VIRT_GICC      0x08010000UL
#define VIRT_RAM_BASE  0x40000000UL
#define VIRT_RAM_SIZE  MEG(1024UL)
#define VIRT_NUM_CPU   4U

/* Interrupt controller */
void init_intrinfo(void)
{
    gic_v2_init(VIRT_GICD, VIRT_GICC);
}

/* Nothing extra in the address space */
void init_asinfo(const unsigned mem) { (void)mem; }

/* SMP: PSCI through HVC, which is what QEMU provides when it loads the kernel itself */
unsigned board_smp_num_cpu(void) { return VIRT_NUM_CPU; }
void board_smp_init(struct smp_entry *smp, const unsigned num_cpus)
{
    (void)num_cpus;
    smp->send_ipi = (void *)&sendipi_gic_v2;
}
int board_smp_start(const unsigned cpu, void (*start)(void))
{
    return psci_smp_start(cpu, start);
}
unsigned board_smp_adjust_num(const unsigned cpu) { return cpu; }

int main(const int argc, char ** const argv)
{
    int opt;
    const struct debug_device debug_devices[] = {
        {   .name = "pl011",
            .defaults[DEBUG_DEV_CONSOLE] = "0x09000000^2.115200.24000000",
            .init = init_pl011,
            .put = put_pl011,
            .callouts[DEBUG_DISPLAY_CHAR] = &display_char_pl011,
            .callouts[DEBUG_POLL_KEY] = &poll_key_pl011,
            .callouts[DEBUG_BREAK_DETECT] = &break_detect_pl011,
        },
    };
    const struct callout_slot callouts[] = {
        { .offset = offsetof(struct callout_entry, reboot), .callout = &reboot_psci_hvc },
    };

    psci_call = psci_hvc;
    add_callout_array(callouts, sizeof callouts);

    select_debug(&debug_devices[0], sizeof(debug_devices[0]));
    while ((opt = getopt(argc, argv, COMMON_OPTIONS_STRING)) != -1) {
        handle_common_option(opt);
    }
    select_debug(debug_devices, sizeof(debug_devices));

    cpu_freq = 0;      /* unknown under emulation; init_cpuinfo leaves it unset */
    cycles_freq = 0;   /* 0: use the generic timer frequency (CNTFRQ_EL0) */
    timer_freq = 0;

    /* RAM, minus the first 2 MB (QEMU puts the device tree there) */
    avoid_ram(VIRT_RAM_BASE, MEG(2UL));
    add_ram(VIRT_RAM_BASE, VIRT_RAM_SIZE);
    alloc_ram(shdr->ram_paddr, shdr->ram_size, 1);

    init_smp();

    if (shdr->flags1 & STARTUP_HDR_FLAGS1_VIRTUAL) {
        init_mmu();
    }
    init_intrinfo();
    init_qtime();
    init_cacheattr();
    init_cpuinfo();
    init_hwinfo();

    add_typed_string(_CS_MACHINE, "QEMU virt (emulated)");
    init_system_private();
    print_syspage();
    return 0;
}
