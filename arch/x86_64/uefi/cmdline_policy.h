/* cmdline_policy.h - which UNSIGNED kernel options the UEFI loader passes on while firmware Secure Boot is active.
 *
 * Under Secure Boot the kernel command line is: kernel.bin's built-in line (zimage.py; covered by KERNEL.SIG / the A/B
 * slot's kernel.sig, so trusted as a whole), then what the loader adds itself (nexus.secureboot=1, the A/B options,
 * `diag` when D is held), then the options of the UNSIGNED sources - \EFI\NEXUS\CMDLINE.TXT on the ESP and the EFI
 * LoadOptions - but only those this allowlist calls harmless: selection of the root/resume/encrypted volumes the
 * installer writes, keyboard layout, display mode, diagnostics, hardware workarounds. Everything that changes a
 * security policy, a debug or test hook, or what runs as init (lockdown=none|integrity, nosmap, nokaslr, kaslr.slide=,
 * init=, roothash=, nexus.slot=, nexus.secureboot=, kguard.probe, *.trace, test options, nexus.install.yes, ...) and
 * every option this list does not know is refused and logged (console, COM1, and the kernel log through
 * boot_info.cmdline_refused). QEMU's fw_cfg opt/nexus/cmdline is hypervisor input - the hypervisor can rewrite guest
 * memory anyway - and is not filtered (the kernel appends it, boot_info.c).
 * The A/B options a first-stage loader hands to a chained slot loader in its LoadOptions (nexus.chained=, nexus.slot=,
 * nexus.trial=, nexus.try=, nexus.rollback=) are accepted only from LoadOptions that carry nexus.chained=1 (`chained`):
 * they choose between kernels that are verified anyway (residual risk: someone who can write boot entries can pick the
 * other signed slot, i.e. roll back to an older signed kernel).
 * Shared with tests/sb_cmdline_test.c (host build). Freestanding; the includer provides bool. */
#ifndef NEXUS_CMDLINE_POLICY_H
#define NEXUS_CMDLINE_POLICY_H

static const char* const cmdline_allowed_words[] = {
    "rootwait", "noresume", "diag", "quiet", "noswap", "lockdown=confidentiality",
    "noioapic", "noapic", "nox2apic", "x2apic", "nosmp", "acpi=off", "acpi.noaml", "nohz=off", "tsc=pmtimer", "tsc=hpet",
    "tick=pit", "tick=lapic", "nvme.apst=keep", "usb-storage.no_uas", "hda.output=hdmi", "hda.output=analog", "hda.immediate",
    "ac97.capture=line", "rd.lvm=0", "lvm=0", "rd.md=0", "md=0", "raid=noautodetect", "nexus.install.encrypt",
    "nexus.install.poweroff", 0};
static const char* const cmdline_allowed_keys[] = {   /* key=value */
    "root=", "resume=", "resume_offset=", "cryptroot=", "cryptroot.name=", "cryptroot.tries=", "rd.luks.uuid=", "rd.lvm.vg=",
    "rd.lvm.lv=", "vconsole.keymap=", "rd.vconsole.keymap=", "video=", "diag.wait=", "acpi_osi=", "nexus.install=", "loglevel=", 0};
static const char* const cmdline_chained_keys[] = {"nexus.chained=", "nexus.slot=", "nexus.trial=", "nexus.try=", "nexus.rollback=", 0};

static bool cmdline_policy_match(const char* option, unsigned length, const char* const* list, bool prefix) {
    for (unsigned i = 0; list[i]; i++) {
        unsigned n = 0; while (list[i][n]) n++;
        if (prefix ? length > n : length == n) {
            unsigned k = 0; while (k < n && option[k] == list[i][k]) k++;
            if (k == n) return true;
        }
    }
    return false;
}
/* One option (no spaces, `length` bytes) from an unsigned source: may it reach the kernel under Secure Boot? */
static bool cmdline_unsigned_allowed(const char* option, unsigned length, bool chained) {
    for (unsigned i = 0; i < length; i++) if (option[i] <= ' ' || option[i] > '~') return false;
    return cmdline_policy_match(option, length, cmdline_allowed_words, false) || cmdline_policy_match(option, length, cmdline_allowed_keys, true) ||
           (chained && cmdline_policy_match(option, length, cmdline_chained_keys, true));
}
#endif
