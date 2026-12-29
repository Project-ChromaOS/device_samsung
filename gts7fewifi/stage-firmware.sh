#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
src=../../toolchains/linux-samsung-gts7fewifi-uefi/firmware-samsung-gts7fewifi/usr/lib/firmware
mkdir -p firmware
(cd "$src" && tar -cf - qcom qca ath11k tsp_focaltech epen keyboard_stm abov) | tar -xf - -C firmware
test -s firmware/qcom/sm7325/samsung/gts7fewifi/modem.mbn

# This DSP module is a separate file on the owner's T733 modem filesystem.
module=modem_pr/so/544_0_0.mbn
image=${T733_MODEM_IMAGE:-../../artifacts/tmp/t733-modem/image}
digest=155af6f6b09f145df7738057f726adc3b262505b2d4eba48a23a200807e42fad
echo "$digest  $image/$module" | sha256sum -c -
install -Dm644 "$image/$module" "firmware/qcom/sm7325/samsung/gts7fewifi/$module"

# Optional local T733XXS9DYF1 speaker protection firmware. Firmware extracted
# from the owner's vendor partition stays in gitignored staging directories.
audio=${T733_VENDOR_AUDIO:-../../artifacts/tmp/vendor-sound}
if [[ -d $audio ]]; then
    (cd "$audio" && sha256sum -c - <<'CHECK'
20a74625b08ac27a69339248abcae50a866a95f184064a6bf872455c78a3907a  cs35l45-dsp1-spk-prot.wmfw
c8d57a606fade51807ed665b8f6b32dc11ec725b8cd93ff0bfd7bc24e1a534bc  cs35l45-dsp1-spk-prot.bin
CHECK
    )
    install -d firmware/cirrus
    install -m 0644 "$audio"/cs35l45-dsp1-spk-prot.{wmfw,bin} firmware/cirrus/
fi
