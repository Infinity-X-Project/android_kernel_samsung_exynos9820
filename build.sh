#!/bin/bash

set -e

DEVICES=("beyond0lte" "beyond1lte" "beyond2lte" "beyondx" "d1" "d1x" "d2s" "d2x" "f62")
KERNEL_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
OUT_BASE="$KERNEL_DIR/out"
AK3_DIR="$KERNEL_DIR/AnyKernel"
AK3_REPO="https://github.com/Lordify97/Anykernel.git"
TOOLCHAIN_DIR="${TOOLCHAIN_DIR:-/home/jay/infinity/prebuilts/clang/host/linux-x86/clang-r584948b}"
GITHUB_REPO="git@github.com:LeDrew2017/FreeRunnerKernel.git"
RELEASE_DIR="$KERNEL_DIR/releases"

export PATH="$TOOLCHAIN_DIR/bin:$PATH"
export ARCH=arm64
export SUBARCH=arm64
export KBUILD_BUILD_USER="Lordify"
export KBUILD_BUILD_HOST="Meow"

if command -v ccache &> /dev/null; then
    export CC="ccache clang -Qunused-arguments"
    export CXX="ccache clang++"
    echo "🚀 Using ccache to speed up compilation."
else
    export CC="clang -Qunused-arguments"
    export CXX="clang++"
fi

ROOT_PROVIDER=""
ROOT_LABEL=""
RELEASE_TAG_VERSION=""

USE_NETHUNTER=false
NETHUNTER_CONFIG="$KERNEL_DIR/arch/arm64/configs/nethunter.config"

perform_clean() {
    echo "🧹 Cleaning all output directories..."
    rm -rf "$OUT_BASE"
    echo "✅ Clean complete."
}

print_header() {
    echo -e "\n=========================================="
    echo "$1"
    echo "=========================================="
}

print_section() {
    echo -e "\n--- $1 ---"
}

configure_root_provider() {
    local config="$1"
    local -a options

    case "$ROOT_PROVIDER" in
        stock)
            options=(--disable KSU --disable KSU_SUSFS)
            ;;
        kernelsu-next)
            options=(--enable KSU_PROVIDER_NEXT --disable KSU_PROVIDER_FINASU
                     --enable KSU --enable KSU_MANUAL_HOOK --enable KSU_SUSFS)
            ;;
        finasu)
            options=(--enable KSU_PROVIDER_FINASU --disable KSU_PROVIDER_NEXT
                     --enable KSU --enable KPROBES --enable KSU_HOOK_SUSFS_INLINE --enable KSU_SUSFS)
            ;;
    esac

    "$KERNEL_DIR/scripts/config" --file "$config" "${options[@]}"
}

build_device() {
    local device="$1"
    local kernel_version="$2"
    local release_subdir="$3"
    local defconfig="exynos9820-${device}_defconfig"
    local out_dir="${OUT_BASE}/${ROOT_PROVIDER}/${device}"
    if [ "$USE_NETHUNTER" = true ]; then
        out_dir="${OUT_BASE}/${ROOT_PROVIDER}-nethunter/${device}"
    fi
    local image_path="$out_dir/arch/arm64/boot/Image"

    echo -e "\n🔧 Starting build for: $device"

    make -C "$KERNEL_DIR" O="$out_dir" "$defconfig" LLVM=1 CC="$CC"

    # Merge NetHunter config fragment on top of defconfig, overriding any conflicts
    if [ "$USE_NETHUNTER" = true ]; then
        if [ ! -f "$NETHUNTER_CONFIG" ]; then
            echo "❌ ERROR: nethunter.config not found at $NETHUNTER_CONFIG"
            return 1
        fi
        echo "🩸 Merging NetHunter config fragment (overrides defconfig where conflicts exist)..."
        "$KERNEL_DIR/scripts/kconfig/merge_config.sh" -m -O "$out_dir" "$out_dir/.config" "$NETHUNTER_CONFIG"
        echo "✅ NetHunter config merged."
    fi

    configure_root_provider "$out_dir/.config"
    if grep -qx 'CONFIG_LLVM_POLLY=y' "$out_dir/.config" &&
        ! clang --target=aarch64-linux-gnu -mllvm -polly -x c -c /dev/null -o /dev/null 2>/dev/null; then
        echo "This Clang build lacks Polly. Building without that optimization."
        "$KERNEL_DIR/scripts/config" --file "$out_dir/.config" --disable LLVM_POLLY
    fi
    make -C "$KERNEL_DIR" O="$out_dir" olddefconfig LLVM=1 CC="$CC"

    if [ "$ROOT_PROVIDER" != stock ] &&
        ! grep -qx 'CONFIG_KSU_SUSFS=y' "$out_dir/.config"; then
        echo "SUSFS could not be enabled for $ROOT_LABEL on $device." >&2
        return 1
    fi

    local build_start=$(date +%s)
    make -C "$KERNEL_DIR" O="$out_dir" -j"$(nproc)" LLVM=1 CC="$CC"
    local build_end=$(date +%s)
    local duration=$((build_end - build_start))

    if [ ! -f "$image_path" ]; then
        echo "❌ Build FAILED for $device after $(printf "%02d:%02d" $((duration/60)) $((duration%60)))"
        return 1
    fi
    echo "✅ Build completed for $device in $(printf "%02d:%02d" $((duration/60)) $((duration%60)))"

    package_kernel "$device" "$kernel_version" "$image_path" "$release_subdir"
}

package_kernel() {
    local device="$1"
    local kernel_version="$2"
    local image_path="$3"
    local release_subdir="$4"

    echo "🧹 Cleaning up old kernel image from AnyKernel directory..."
    rm -f "${AK3_DIR}/Image"

    echo "📦 Copying new kernel Image to AnyKernel directory..."
    cp "$image_path" "$AK3_DIR/Image"

    pushd "$AK3_DIR" > /dev/null

    local version_suffix=""

    if [ "$ROOT_PROVIDER" != stock ]; then
        version_suffix="-$ROOT_LABEL"
    fi

    # Add NetHunter to suffix if enabled
    if [ "$USE_NETHUNTER" = true ]; then
        version_suffix="${version_suffix}-NetHunter"
    fi

    local zip_name="FrEeRuNnErKeRnEl-${device}-${kernel_version}${version_suffix}-Anykernel3.zip"
    echo "📦 Creating AnyKernel zip: $zip_name..."
    sed -i "/device.name1=.*/c\device.name1=$device" $AK3_DIR/anykernel.sh
    zip -r9 "$zip_name" * -x .git\* README.md\* > /dev/null

    if [ -f "$zip_name" ]; then
        mkdir -p "$release_subdir"
        mv "$zip_name" "$release_subdir/"
        echo "✅ Packaged $zip_name successfully."
        rm -f Image
    else
        echo "❌ Failed to create AnyKernel zip for $device."
    fi

    popd > /dev/null
}

build_selected_devices() {
    local selected_devices=("$@")

    print_header "🚀 Building selected devices: ${selected_devices[*]}"

    local release_subdir="$RELEASE_DIR/$ROOT_PROVIDER"
    if [ "$USE_NETHUNTER" = true ]; then
        release_subdir="$release_subdir-nethunter"
    fi
    mkdir -p "$release_subdir"

    local first_device=true
    for device in "${selected_devices[@]}"; do
        echo "=================================================="
        echo "Processing: $device"

        local defconfig_path="arch/arm64/configs/exynos9820-${device}_defconfig"
        if [ ! -f "$defconfig_path" ]; then
            echo "⚠️ Defconfig for $device not found. Skipping."
            continue
        fi

        local raw_version=$(grep 'CONFIG_LOCALVERSION=' "$defconfig_path" | cut -d'"' -f2)
        local kernel_version=$(echo "$raw_version" | grep -oP 'v[0-9]+(\.[0-9]+)*')

        if [ -z "$kernel_version" ]; then
            echo "⚠️ Could not extract kernel version for $device. Skipping."
            continue
        fi
        echo "📖 Detected kernel version for $device: $kernel_version"

        if [ "$first_device" = true ]; then
            RELEASE_TAG_VERSION="$kernel_version"
            first_device=false
        fi

        build_device "$device" "$kernel_version" "$release_subdir"
    done

    echo -e "\n✅ All selected device builds complete."
}

create_github_release() {
    if [ -z "$RELEASE_TAG_VERSION" ]; then
        echo "⚠️ Kernel version for release tag not set. Skipping release."
        return
    fi

    print_section "GitHub Release"
    echo "Select which builds to release:"
    echo "  1) All builds in releases folder"
    echo "  2) Only Stock builds (releases/stock)"
    echo "  3) Only KernelSU-Next builds (releases/kernelsu-next)"
    echo "  4) Only FinaSU builds (releases/finasu)"
    read -p "Select option (1-4) [default: 1]: " release_choice

    local zip_files=()
    case "$release_choice" in
        2)
            if [ -d "$RELEASE_DIR/stock" ]; then
                while IFS= read -r -d '' file; do
                    zip_files+=("$file")
                done < <(find "$RELEASE_DIR/stock" -name "*.zip" -print0)
                echo "✔ Selected: Stock builds only"
            else
                echo "⚠️ Stock folder not found."
            fi
            ;;
        3|4)
            local provider=kernelsu-next
            if [ "$release_choice" = 4 ]; then
                provider=finasu
            fi
            if [ -d "$RELEASE_DIR/$provider" ]; then
                while IFS= read -r -d '' file; do
                    zip_files+=("$file")
                done < <(find "$RELEASE_DIR/$provider" -name "*.zip" -print0)
            else
                echo "$provider release folder not found."
            fi
            ;;
        1|"")
            while IFS= read -r -d '' file; do
                zip_files+=("$file")
            done < <(find "$RELEASE_DIR" -name "*.zip" -print0)
            echo "✔ Selected: All builds"
            ;;
        *)
            echo "❌ Invalid selection. Using all builds."
            while IFS= read -r -d '' file; do
                zip_files+=("$file")
            done < <(find "$RELEASE_DIR" -name "*.zip" -print0)
            ;;
    esac

    if [ ${#zip_files[@]} -eq 0 ]; then
        echo "⚠️ No .zip files found. Skipping release."
        return
    fi

    read -p "Do you want to create a GitHub release with tag '$RELEASE_TAG_VERSION'? (y/N): " choice
    if [[ "$choice" != "y" && "$choice" != "Y" ]]; then
        echo "Skipping GitHub release."
        return
    fi

    read -p "Enter Release Title: " release_title

    local temp_notes_file=$(mktemp)
    echo "Press Enter to open your default editor (${EDITOR:-nano}) to write the release notes."
    read -r
    ${EDITOR:-nano} "$temp_notes_file"

    if [ ! -s "$temp_notes_file" ]; then
        echo "❌ Release notes are empty. Aborting release."
        rm "$temp_notes_file"
        exit 1
    fi

    echo "🚀 Creating release and uploading artifacts..."
    gh release create "$RELEASE_TAG_VERSION" "${zip_files[@]}" \
        -R "$GITHUB_REPO" \
        --title "$release_title" \
        --notes-file "$temp_notes_file"

    echo "✅ GitHub release created successfully."
    rm "$temp_notes_file"
}

get_build_type_selection() {
    local build_choice

    case "${KSU_NEXT:-n}:${FINA_SU:-n}" in
        y:n) ROOT_PROVIDER=kernelsu-next ;;
        n:y) ROOT_PROVIDER=finasu ;;
        n:n) ;;
        y:y)
            echo "Set only one of KSU_NEXT=y and FINA_SU=y." >&2
            return 1
            ;;
        *)
            echo "KSU_NEXT and FINA_SU accept y or n." >&2
            return 1
            ;;
    esac
    if [ -z "$ROOT_PROVIDER" ]; then
        print_section "Build Type Selection"
        echo "  1) Stock"
        echo "  2) KernelSU-Next Legacy"
        echo "  3) FinaSU"
        echo "  4) KernelSU-Next Legacy + NetHunter"
        echo "  5) FinaSU + NetHunter"
        read -rp "Select option (1-5) [default: 1]: " build_choice
        case "${build_choice:-1}" in
            2) ROOT_PROVIDER=kernelsu-next ;;
            3) ROOT_PROVIDER=finasu ;;
            4) ROOT_PROVIDER=kernelsu-next; USE_NETHUNTER=true ;;
            5) ROOT_PROVIDER=finasu; USE_NETHUNTER=true ;;
            *) ROOT_PROVIDER=stock ;;
        esac
    fi

    case "$ROOT_PROVIDER" in
        stock) ROOT_LABEL=Stock ;;
        kernelsu-next) ROOT_LABEL=KernelSU-Next ;;
        finasu) ROOT_LABEL=FinaSU ;;
    esac
    echo "Selected $ROOT_LABEL"
}

get_device_selection() {
    echo -e "\nPlease select device(s) to build:" >&2
    for i in "${!DEVICES[@]}"; do
        printf "  %2d) %s\n" "$((i+1))" "${DEVICES[i]}" >&2
    done
    local all_option_num=$(( ${#DEVICES[@]} + 1 ))
    printf "  %2d) %s\n" "$all_option_num" "Build All Devices" >&2

    echo -e "\nYou can select:" >&2
    echo "  - A single device (e.g., 1)" >&2
    echo "  - Multiple devices separated by spaces (e.g., 1 3 5)" >&2
    echo "  - $all_option_num for all devices" >&2
    read -p "Enter selection: " selection

    IFS=' ' read -ra SELECTIONS <<< "$selection"

    local selected_devices=()
    local build_all=false

    for sel in "${SELECTIONS[@]}"; do
        if ! [[ "$sel" =~ ^[0-9]+$ ]]; then
            echo "❌ Invalid selection: $sel. Please enter numbers only."
            exit 1
        fi

        if [ "$sel" -eq "$all_option_num" ]; then
            build_all=true
            break
        fi

        if [ "$sel" -lt 1 ] || [ "$sel" -gt "${#DEVICES[@]}" ]; then
            echo "❌ Invalid selection: $sel. Please enter a number between 1 and $all_option_num."
            exit 1
        fi

        selected_devices+=("${DEVICES[((sel-1))]}")
    done

    if [ "$build_all" = true ]; then
        echo "all"
    else
        if [ ${#selected_devices[@]} -eq 0 ]; then
            echo "❌ No valid devices selected."
            exit 1
        fi
        echo "${selected_devices[@]}"
    fi
}


# KernelSU-Next and FinaSU are submodules. The Kconfig tree sources both of
# them, so they have to be checked out for every build, stock included.
ensure_root_provider_sources() {
    local sub

    if [ -e "$KERNEL_DIR/.git" ]; then
        git -C "$KERNEL_DIR" submodule update --init KernelSU-Next FinaSU ||
            { echo "Could not fetch the KernelSU-Next and FinaSU submodules." >&2; return 1; }
    fi
    for sub in KernelSU-Next FinaSU; do
        if [ ! -f "$KERNEL_DIR/$sub/kernel/Kconfig" ]; then
            echo "$sub is missing. Run: git submodule update --init" >&2
            return 1
        fi
    done
}

main() {
    if [[ "${1:-}" == "--help" ]]; then
        echo "Usage: KSU_NEXT=y ./build.sh"
        echo "       FINA_SU=y ./build.sh"
        echo "Without either flag, select a build type in the menu."
        return
    fi
    if [[ "${1:-}" == "--clean" ]]; then
        perform_clean
        exit 0
    fi

    cd "$KERNEL_DIR"
    ensure_root_provider_sources || exit 1
    get_build_type_selection

    for cmd in git zip gh clang clang++; do
        if ! command -v "$cmd" &> /dev/null; then
            echo "❌ $cmd is not installed. Please install it to continue."
            exit 1
        fi
    done

    echo "Using Clang at $(command -v clang)"
    clang --version
    if clang --target=aarch64-linux-gnu -Werror=unknown-warning-option \
        -Wno-unused-but-set-global -x c -c /dev/null -o /dev/null 2>/dev/null; then
        export KCFLAGS="${KCFLAGS:+$KCFLAGS }-Wno-unused-but-set-global"
    fi

    if [ ! -d "$AK3_DIR" ]; then
        echo "AnyKernel directory not found. Cloning from repository..."
        git clone "$AK3_REPO" "$AK3_DIR"
    fi

    mkdir -p "$RELEASE_DIR"

    local device_selection=$(get_device_selection)
    local selected_devices=()

    if [ "$device_selection" == "all" ]; then
        selected_devices=("${DEVICES[@]}")
        echo -e "\n👍 You selected: Build All Devices"
    else
        read -ra selected_devices <<< "$device_selection"
        echo -e "\n👍 You selected: ${selected_devices[*]}"
    fi

    build_selected_devices "${selected_devices[@]}"

    if [ "$device_selection" == "all" ]; then
        create_github_release
    else
        echo -e "\n🎉 Build complete for selected devices."
    fi
}

main "$@"
