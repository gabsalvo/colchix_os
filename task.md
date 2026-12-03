# SKYLAKE-LLM-840G3 — Task Tracker

- [x] Inspect repository, branch, GitHub CLI auth, and upstream dependency versions
- [x] Author `implementation_plan.md`, `task.md`, and `.gitattributes` (enforce LF line endings)
- [x] Implement `kernel/build_kernel.sh` (Linux 6.12 LTS monolithic Skylake kernel + dynamic firmware bundling + RAPL/powercap + eDP fix)
- [x] Implement `inference/build_llama.sh` (Alpine/musl Skylake AVX2+FMA3+F16C+BMI2 build + no-AVX512 disassembly verification)
- [x] Implement `rootfs/build_rootfs.sh` and overlay scripts (`/sbin/init`, `skylake-tune.sh`, `wifi-connect`, `rw-data`, `ro-data`, `fetch-model` with 16 GB Skylake model presets, `use-model`, `start-llm`, `export-ram`, `flash-to-ssd`, `ssh-toggle`)
- [x] Implement `image/build_image.sh` (pure-userspace 3-partition GPT image assembly without `losetup`/`mount`)
- [x] Implement `scripts/verify_qemu.sh` (automated OVMF + `-cpu Skylake-Client` headless verification suite)
- [x] Implement `.github/workflows/build-appliance.yml` and `README.md`
- [x] Push to `origin main`, run GitHub Actions cloud build, resolve all CI issues, pass 100% green headless QEMU verification (24.3 MB idle RAM), and publish rolling `latest` GitHub Release (`skylake-llm-840g3.img.xz` + `SHA256SUMS.txt`)
