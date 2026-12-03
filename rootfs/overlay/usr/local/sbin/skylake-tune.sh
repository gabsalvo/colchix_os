#!/bin/sh
# SKYLAKE-LLM-840G3 — Skylake CPU, HWP EPP, Memory & Intel RAPL Power Tuning
# All operations are best-effort (|| true) so headless QEMU and locked firmwares boot cleanly.

# 1. CPU frequency governor -> performance across all cores (cpu0..cpu3)
for gov in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do
    [ -w "$gov" ] && echo performance > "$gov" 2>/dev/null || true
done

# 2. Skylake HWP Energy Performance Preference -> performance
for epp in /sys/devices/system/cpu/cpufreq/policy*/energy_performance_preference; do
    [ -w "$epp" ] && echo performance > "$epp" 2>/dev/null || true
done

# 3. Transparent Huge Pages -> always, and allow aggressive mmap overcommit for GGUF weights
[ -w /sys/kernel/mm/transparent_hugepage/enabled ] && \
    echo always > /sys/kernel/mm/transparent_hugepage/enabled 2>/dev/null || true
[ -w /sys/kernel/mm/transparent_hugepage/defrag ] && \
    echo defer+madvise > /sys/kernel/mm/transparent_hugepage/defrag 2>/dev/null || true
[ -w /proc/sys/vm/overcommit_memory ] && \
    echo 1 > /proc/sys/vm/overcommit_memory 2>/dev/null || true

# 4. Intel RAPL sustained power limits (best-effort PL1=22W, PL2=25W on EliteBook 840 G3)
RAPL_DIR="/sys/class/powercap/intel-rapl:0"
if [ -d "$RAPL_DIR" ] && [ -w "$RAPL_DIR/constraint_0_power_limit_uw" ]; then
    CUR_PL1="$(cat "$RAPL_DIR/constraint_0_power_limit_uw" 2>/dev/null || echo unknown)"
    CUR_PL2="$(cat "$RAPL_DIR/constraint_1_power_limit_uw" 2>/dev/null || echo unknown)"
    echo "[skylake-tune] Current Intel RAPL limits: PL1=${CUR_PL1} uW, PL2=${CUR_PL2} uW"

    echo 22000000 > "$RAPL_DIR/constraint_0_power_limit_uw" 2>/dev/null || true
    if [ -w "$RAPL_DIR/constraint_1_power_limit_uw" ]; then
        echo 25000000 > "$RAPL_DIR/constraint_1_power_limit_uw" 2>/dev/null || true
    fi

    NEW_PL1="$(cat "$RAPL_DIR/constraint_0_power_limit_uw" 2>/dev/null || echo unknown)"
    NEW_PL2="$(cat "$RAPL_DIR/constraint_1_power_limit_uw" 2>/dev/null || echo unknown)"
    echo "[skylake-tune] Applied Intel RAPL limits: PL1=${NEW_PL1} uW, PL2=${NEW_PL2} uW"
fi

exit 0
