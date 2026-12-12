# ARM SHA-256 instruction counts

One 2 KiB update compressed 32 blocks into one or two independent SHA-256
states. Both Unicorn 2.1.4 CPU models (PXA255 and PXA270) produced these
instruction counts. Each row includes entry, request decoding and state
writeback. The test starts on a block boundary with no buffered prefix.

| States | Input address | Before (`6e16219`) | After | Reduction |
| ---: | --- | ---: | ---: | ---: |
| 1 | Word-aligned | 70,607 | 66,735 | 5.48% |
| 1 | Offset by one byte | 73,487 | 68,239 | 7.14% |
| 2 | Word-aligned | 119,058 | 104,281 | 12.41% |
| 2 | Offset by one byte | 122,098 | 105,785 | 13.36% |

The ARM resource shrank from 12,276 to 7,560 bytes (38.4%). Single and
paired updates now share the same schedule expansion and round code.
The rounds use ARM's shifted operands to combine rotations with XORs and
additions. Explicit byte loads avoid a redundant byte swap on unaligned input.
Keeping the full schedule on the stack increases the estimated ARM stack
for a paired update without prefixes from 424 to 512 bytes. For a one-shot
digest, the deepest active path through finalization grew from 584 to 792
bytes. These estimates sum GCC's `-fstack-usage` frames along each call path.

These are dynamic instruction counts for the ARM code alone. They exclude
the 68K bridge, digest finalization, storage, TLS and any CPU timing effects.
They do not predict elapsed sync time.

## Reproduce

Run from the repository root with the project toolchain in
`../palm-toolchain`. The measurements used `arm-none-eabi-gcc` 16.1.0 and
the Makefile's ARMv4T `-O3` flags. The commands build only the two resources.

```sh
out="$PWD/build/arm-sha256-comparison"
mkdir -p "$out/before"
git archive 6e16219 Makefile palm-tls.rev sha256-armlet.lkr src/sha256.c src/sha256.h \
    | tar -x -C "$out/before"
make -C "$out/before" PALM_TOOLCHAIN_ROOT="$PWD/../palm-toolchain" \
    BUILD_DIR="$out/before/build" "$out/before/build/sha256-armlet.bin"
make BUILD_DIR="$out/after" "$out/after/sha256-armlet.bin"
python3 -m venv "$out/venv"
"$out/venv/bin/python" -m pip install unicorn==2.1.4
"$out/venv/bin/python" docs/benchmarks/arm-sha256-optimization/compare.py \
    "$out/before/build/sha256-armlet.bin" "$out/after/sha256-armlet.bin"
```

[The script](compare.py) feeds repeating bytes 0 through 255 and uses
initial state words 1 through 8 and 9 through 16. For each CPU model it
checks 80 streaming cases against the baseline, including shared and
distinct prefixes. It also checks each binary against Python's `hashlib`
for 520 complete digests at four input alignments, with lengths 0 through
127, 2,048 and 16,384 bytes.
