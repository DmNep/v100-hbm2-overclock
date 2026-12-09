//  NvidiaV100Hbm - PawnIO module for the v100-hbm2-overclock tool.
//
//  This library is free software; you can redistribute it and/or
//  modify it under the terms of the GNU Lesser General Public
//  License as published by the Free Software Foundation; either
//  version 2.1 of the License, or (at your option) any later version.
//
//  This library is distributed in the hope that it will be useful,
//  but WITHOUT ANY WARRANTY; without even the implied warranty of
//  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
//  Lesser General Public License for more details.
//
//  You should have received a copy of the GNU Lesser General Public
//  License along with this library; if not, write to the Free Software
//  Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
//
//  SPDX-License-Identifier: LGPL-2.1-or-later
//
//  Register map and write sequence: FBR-RAM-Downloader v100-unlock (MIT).
//
//  What this module can do, and nothing else:
//   - read 32-bit registers of BAR0 of an NVIDIA GV100 (Tesla V100, Titan V),
//     except the window 0x988000-0x98BFFF, where a read hangs the PRI ring;
//   - write ONE register, the multicast HBM2 PLL coefficient (0x98BC98), and
//     only a value that changes the NDIV field (bits 8-15) of the coefficient
//     the memory partitions already hold, within NDIV 60..82.
//  The card is checked on every call: NVIDIA display class, memory decoding
//  on, a 64-bit or 32-bit memory BAR0, and PMC_BOOT_0 equal to GV100.

#include <pawnio.inc>

#define PCI_VENDOR_ID_NVIDIA       0x10DE

#define PCI_COMMAND                0x04
#define PCI_COMMAND_MEMORY         0x02
#define PCI_CLASS_REVISION         0x08
#define PCI_CLASS_DISPLAY          0x03
#define PCI_BAR0_LOW               0x10
#define PCI_BAR0_HIGH              0x14
#define PCI_BAR_IO                 0x01
#define PCI_BAR_TYPE_MASK          0x06
#define PCI_BAR_TYPE_32            0x00
#define PCI_BAR_TYPE_64            0x04

#define BAR0_SIZE                  0x1000000
#define NV_PMC_BOOT_0              0x000000
#define NV_PMC_BOOT_0_GV100        0x140000A1

#define HBM_PLL_COEFF_MC           0x98BC98
#define HBM_NO_READ_START          0x988000
#define HBM_NO_READ_END            0x98C000
#define HBM_FBPA0_COEFF            0x903C98
#define HBM_NDIV_MASK              0xFF00
#define HBM_NDIV_SHIFT             8
#define HBM_NDIV_MIN               60
#define HBM_NDIV_MAX               82

// One target card per module instance. PCI identity and BAR0 are checked on
// every request; the mapping is only replaced when either changes.
new g_bdf = -1;
new g_didvid = 0;
new g_bar0 = 0;
new VA:g_va = NULL;

NTSTATUS:get_bar0(bus, device, function, &didvid, &bar0) {
    didvid = 0;
    bar0 = 0;

    new NTSTATUS:status = pci_config_read_dword(bus, device, function, 0, didvid);
    if (!NT_SUCCESS(status))
        return status;
    if ((didvid & 0xFFFF) != PCI_VENDOR_ID_NVIDIA)
        return STATUS_NOT_SUPPORTED;

    new class_revision = 0;
    status = pci_config_read_dword(bus, device, function, PCI_CLASS_REVISION, class_revision);
    if (!NT_SUCCESS(status))
        return status;
    if (((class_revision >> 24) & 0xFF) != PCI_CLASS_DISPLAY)
        return STATUS_NOT_SUPPORTED;

    new command = 0;
    status = pci_config_read_word(bus, device, function, PCI_COMMAND, command);
    if (!NT_SUCCESS(status))
        return status;
    if (!(command & PCI_COMMAND_MEMORY))
        return STATUS_DEVICE_NOT_READY;

    new bar_low = 0;
    status = pci_config_read_dword(bus, device, function, PCI_BAR0_LOW, bar_low);
    if (!NT_SUCCESS(status))
        return status;
    if (bar_low & PCI_BAR_IO)
        return STATUS_NOT_SUPPORTED;

    new bar_type = bar_low & PCI_BAR_TYPE_MASK;
    if (bar_type == PCI_BAR_TYPE_32) {
        bar0 = bar_low & 0xFFFFFFF0;
    } else if (bar_type == PCI_BAR_TYPE_64) {
        new bar_high = 0;
        status = pci_config_read_dword(bus, device, function, PCI_BAR0_HIGH, bar_high);
        if (!NT_SUCCESS(status))
            return status;
        bar0 = ((bar_high & 0xFFFFFFFF) << 32) | (bar_low & 0xFFFFFFF0);
    } else {
        return STATUS_NOT_SUPPORTED;
    }

    return bar0 == 0 ? STATUS_NOT_SUPPORTED : STATUS_SUCCESS;
}

unmap_card() {
    if (g_va != NULL)
        io_space_unmap(g_va, BAR0_SIZE);

    g_bdf = -1;
    g_didvid = 0;
    g_bar0 = 0;
    g_va = NULL;
}

// Finds the card, checks it is a GV100 and maps BAR0 (once per card).
NTSTATUS:ensure_card(in[], &didvid) {
    new bus = in[0];
    new device = in[1];
    new function = in[2];

    if (bus < 0 || bus > 0xFF || device < 0 || device > 0x1F || function < 0 || function > 0x07)
        return STATUS_INVALID_PARAMETER;

    new bdf = (bus << 8) | (device << 3) | function;
    new bar0 = 0;
    new NTSTATUS:status = get_bar0(bus, device, function, didvid, bar0);
    if (!NT_SUCCESS(status)) {
        if (g_bdf == bdf)
            unmap_card();
        return status;
    }

    if (g_va != NULL && g_bdf == bdf && g_didvid == didvid && g_bar0 == bar0)
        return STATUS_SUCCESS;

    unmap_card();

    new VA:va = io_space_map(bar0, BAR0_SIZE);
    if (va == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    new boot0 = 0;
    status = virtual_read_dword(va + NV_PMC_BOOT_0, boot0);
    if (!NT_SUCCESS(status)) {
        io_space_unmap(va, BAR0_SIZE);
        return status;
    }
    if ((boot0 & 0xFFFFFFFF) != NV_PMC_BOOT_0_GV100) {
        io_space_unmap(va, BAR0_SIZE);
        return STATUS_NOT_SUPPORTED;
    }

    g_bdf = bdf;
    g_didvid = didvid;
    g_bar0 = bar0;
    g_va = va;
    return STATUS_SUCCESS;
}

/// Check that the device is a GV100 and report its identity.
///
/// @param in [0] = Bus, [1] = Device, [2] = Function
/// @param in_size Must be 3
/// @param out [0] = PCI vendor/device id dword, [1] = PMC_BOOT_0
/// @param out_size Must be 2
/// @return STATUS_SUCCESS for a GV100, STATUS_NOT_SUPPORTED for any other device
DEFINE_IOCTL_SIZED(ioctl_identify, 3, 2) {
    new didvid = 0;
    new NTSTATUS:status = ensure_card(in, didvid);
    if (!NT_SUCCESS(status))
        return status;

    out[0] = didvid;
    return virtual_read_dword(g_va + NV_PMC_BOOT_0, out[1]);
}

/// Read one 32-bit register of BAR0 of a GV100.
///
/// @param in [0] = Bus, [1] = Device, [2] = Function, [3] = Register offset
///           (4-byte aligned, below 16 MiB, outside 0x988000-0x98BFFF)
/// @param in_size Must be 4
/// @param out [0] = Register value
/// @param out_size Must be 1
/// @return An NTSTATUS
DEFINE_IOCTL_SIZED(ioctl_read_register, 4, 1) {
    new offset = in[3];
    if (offset < 0 || offset >= BAR0_SIZE || (offset & 3) != 0)
        return STATUS_INVALID_PARAMETER;
    if (offset >= HBM_NO_READ_START && offset < HBM_NO_READ_END)
        return STATUS_INVALID_PARAMETER;

    new didvid = 0;
    new NTSTATUS:status = ensure_card(in, didvid);
    if (!NT_SUCCESS(status))
        return status;

    return virtual_read_dword(g_va + offset, out[0]);
}

/// Write the multicast HBM2 PLL coefficient of a GV100.
///
/// The value must differ from the coefficient currently held by memory
/// partition 0 only in the NDIV field (bits 8-15), and NDIV must be 60..82.
/// Every other bit (dividers, enables) must stay as the card has it.
///
/// @param in [0] = Bus, [1] = Device, [2] = Function, [3] = New coefficient
/// @param in_size Must be 4
/// @param out [0] = Coefficient of memory partition 0 before the write
/// @param out_size Must be 1
/// @return An NTSTATUS
DEFINE_IOCTL_SIZED(ioctl_set_hbm_coefficient, 4, 1) {
    new value = in[3] & 0xFFFFFFFF;
    new ndiv = (value & HBM_NDIV_MASK) >> HBM_NDIV_SHIFT;
    if (ndiv < HBM_NDIV_MIN || ndiv > HBM_NDIV_MAX)
        return STATUS_INVALID_PARAMETER;

    new didvid = 0;
    new NTSTATUS:status = ensure_card(in, didvid);
    if (!NT_SUCCESS(status))
        return status;

    new current = 0;
    status = virtual_read_dword(g_va + HBM_FBPA0_COEFF, current);
    if (!NT_SUCCESS(status))
        return status;
    current = current & 0xFFFFFFFF;
    if (current == 0xFFFFFFFF || (current & 0xFFFF0000) == 0xBADF0000)
        return STATUS_DEVICE_DATA_ERROR;
    if ((value & ~HBM_NDIV_MASK) != (current & ~HBM_NDIV_MASK))
        return STATUS_INVALID_PARAMETER;

    out[0] = current;
    return virtual_write_dword(g_va + HBM_PLL_COEFF_MC, value);
}

NTSTATUS:main() {
    if (get_arch() != ARCH_X64)
        return STATUS_NOT_SUPPORTED;

    return STATUS_SUCCESS;
}

public NTSTATUS:unload() {
    unmap_card();

    return STATUS_SUCCESS;
}
