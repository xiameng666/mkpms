# KernelPatch Module build system
# Usage: just build-hide-maps

# Toolchain
toolchain := "C:/Users/24151/Documents/GitHub/无痕hook/KernelPatch/arm-gnu-toolchain-15.2.rel1-mingw-w64-x86_64-aarch64-none-elf/bin"
cc := toolchain / "aarch64-none-elf-gcc.exe"

# Paths
kp_kernel := "C:/Users/24151/Documents/GitHub/mkpms/.kp/kernel"
project := "C:/Users/24151/Documents/GitHub/mkpms"
build_dir := project / "build"

# Kernel include directories
includes := "-I" + kp_kernel / "include" + \
    " -I" + kp_kernel / "linux/include" + \
    " -I" + kp_kernel / "linux/arch/arm64/include" + \
    " -I" + kp_kernel / "linux/tools/arch/arm64/include" + \
    " -I" + kp_kernel / "patch/include" + \
    " -I" + kp_kernel + \
    " -I" + project / "kpms"

# Common compile flags for KPM
cflags := "-Os -fno-stack-protector -fno-builtin -nostdinc -fno-PIC -mno-outline-atomics -mcmodel=large -fno-asynchronous-unwind-tables -fno-unwind-tables -DNDEBUG -g0"

# Build hide-maps.kpm
build-hide-maps:
    mkdir -p "{{build_dir}}"
    "{{cc}}" {{cflags}} {{includes}} -c "{{project}}/kpms/hide-maps/hidemaps.c" -o "{{build_dir}}/hidemaps.o"
    "{{cc}}" -r -o "{{build_dir}}/hide-maps.kpm" "{{build_dir}}/hidemaps.o"
    @echo "Done: {{build_dir}}/hide-maps.kpm"

# Build any KPM module: just build-kpm <module-name> <source.c>
build-kpm name src:
    mkdir -p "{{build_dir}}"
    "{{cc}}" {{cflags}} {{includes}} -c "{{project}}/kpms/{{name}}/{{src}}" -o "{{build_dir}}/{{name}}.o"
    "{{cc}}" -r -o "{{build_dir}}/{{name}}.kpm" "{{build_dir}}/{{name}}.o"
    @echo "Done: {{build_dir}}/{{name}}.kpm"

# Clean build outputs
clean:
    rm -rf "{{build_dir}}"

# List all KPM modules
list:
    @ls -d "{{project}}"/kpms/*/
