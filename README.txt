Exynos 9820 Linux 4.14 root provider builds
=========================================

Run ./build.sh for the build-type and device menus. Choose Stock,
KernelSU-Next Legacy, FinaSU, or either root provider with NetHunter.

To select the root provider from the environment and go straight to
device selection, run one of:

    KSU_NEXT=y ./build.sh
    FINA_SU=y ./build.sh

Both providers use the same Linux 4.14 SUSFS v2.5.0 backport. Select one
provider per kernel image and use its corresponding Android manager.
Each provider is a submodule (KernelSU-Next and FinaSU, branch legacy-4.14)
that carries its Linux 4.14 changes, linked into drivers/kernelsu-next and
drivers/finasu. Clone with --recurse-submodules or run
git submodule update --init; build.sh does this itself.
The provider is chosen with a config fragment merged over the defconfig:
arch/arm64/configs/kernelsu-next.config, finasu.config or stock.config.

The SUSFS backport retains the Exynos 4.14 VFS integration. It adds the
v2.5.0 control validation, bounded path refresh rules, and package UID
refresh behavior from the Exynos mainline port. SUSFS reports NON-GKI.

FinaSU uses its built-in inline backend on this kernel. Its syscall-table
network isolation and module acknowledgement features require a newer
syscall ABI. The separate policy-shadowing feature requires a newer
SELinux policy layout. The shared SUSFS controls remain available.
