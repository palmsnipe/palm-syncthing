# ARM SHA-256 instruction counts

One 2 KiB update compressed 32 blocks into one or two independent SHA-256
states. Both Unicorn 2.1.4 CPU models (PXA255 and PXA270) produced these
instruction counts. Each row includes entry, request decoding and state
writeback. The test starts on a block boundary with no buffered prefix.

| States | Input address | `6e16219` | `ac572ce` | Reduction |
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

## ARMv4T schedule and compression

The [assembly routines](../../../src/sha256_arm.S) keep the two latest
schedule words in registers, load groups of words together and rotate
the register assignments across eight rounds. They use byte loads for
unaligned input. The bridge still processes both states from the same
schedule. The portable 68K implementation is unchanged.

| States | Input address | `ac572ce` | ARMv4T assembly | Reduction |
| ---: | --- | ---: | ---: | ---: |
| 1 | Word-aligned | 66,735 | 58,609 | 12.18% |
| 1 | Offset by one byte | 68,239 | 60,497 | 11.35% |
| 2 | Word-aligned | 104,281 | 93,467 | 10.37% |
| 2 | Offset by one byte | 105,785 | 95,355 | 9.86% |

The ARM resource shrank another 1,220 bytes to 6,340. The two new
routines use 36 and 40 bytes of stack and never call each other. Adding
their frames to the compiler estimates gives 480 bytes for a paired
update and 760 for the deepest one-shot digest, both down 32 bytes.

These are dynamic instruction counts for the ARM code alone. They exclude
the 68K bridge, digest finalization, storage, TLS and any CPU timing effects.
See the [TX timings](../tx-patch-verification) for complete syncs.

## Reproduce

Run from the repository root with the project toolchain in
`../palm-toolchain`. The measurements used `arm-none-eabi-gcc` 16.1.0 and
the Makefile's ARMv4T `-O3` flags. The commands build the SHA-256 resources.

```sh
out="$PWD/build/arm-sha256-comparison"
python3 -m venv "$out/venv"
"$out/venv/bin/python" -m pip install unicorn==2.1.4
for rev in 6e16219 ac572ce; do
    mkdir -p "$out/$rev"
    git archive "$rev" Makefile palm-tls.rev sha256-armlet.lkr src/sha256.c src/sha256.h \
        | tar -x -C "$out/$rev"
    make -C "$out/$rev" PALM_TOOLCHAIN_ROOT="$PWD/../palm-toolchain" \
        BUILD_DIR="$out/$rev/build" "$out/$rev/build/sha256-armlet.bin"
done
make BUILD_DIR="$out/after" test-arm-sha256 PYTHON="$out/venv/bin/python"
"$out/venv/bin/python" tests/test_sha256_arm.py \
    "$out/6e16219/build/sha256-armlet.bin" "$out/ac572ce/build/sha256-armlet.bin"
"$out/venv/bin/python" tests/test_sha256_arm.py \
    "$out/ac572ce/build/sha256-armlet.bin" "$out/after/sha256-armlet.bin"
```

[The test](../../../tests/test_sha256_arm.py) measures repeating bytes 0 through
255 with initial state words 1 through 8 and 9 through 16. For each CPU
model it checks 100 streaming cases against the baseline using varied
input up to 16 KiB plus shared or distinct prefixes. It independently
checks the same cases from the standard initial state against Python's
`hashlib`, along with 520
one-shot digests at four input alignments, with lengths 0 through 127,
2,048 and 16,384 bytes. Every call must preserve r4–r11 and the stack pointer.
