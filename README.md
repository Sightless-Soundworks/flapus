# flapus

flapus is an Opus and FLAC encoder and decoder written in C. It works as a
single-header library (`flapus.h`) and as a command-line tool (`flapus`), and it
needs nothing besides the C library. The aim is the best possible encoding and
decoding.

| Format | Encoder | Decoder |
|--------|---------|---------|
| Ogg Opus | libopus itself (current git), built in, for the **best possible encoding** | libopus itself (current git) with opusfile and opusdec handling, made for the **best possible decoding** |
| FLAC | own encoder built for the **smallest files** (0.8-1.0 % below `flac -8` within the FLAC subset, 1.5-2.3 % with `--lax` at level 8) | complete RFC 9639 decoder, byte-identical WAV output to `flac -d` |

Any input converts to any output: WAV, FLAC, Ogg FLAC (input only) and Ogg Opus. That
includes FLAC → Opus, Opus → FLAC and FLAC → FLAC (recompression).

Please Note: this tool has been created with the help of AI, so not everything might be perfect. All contributions and feedback are very welcome.

## Installing

Ready-made command line tools for Windows, Linux and macOS are on the
[releases page](https://github.com/Sightless-Soundworks/flapus/releases).

On Windows, [Scoop](https://scoop.sh) installs and updates flapus from the manifest in
`bucket/`:

```powershell
scoop bucket add flapus https://github.com/Sightless-Soundworks/flapus
scoop install flapus/flapus
```

`scoop update flapus` then fetches new releases.

## Folder layout

```
bucket/            Scoop manifest (flapus.json)
flapus.h           the single-file library (generated from src/ and LICENSE)
flapus_cli.c       command line tool
src/               library sources (see NOTES.md for the file map)
tools/             amalgamate.py, comparison scripts, the libopus generator
test/              regression scripts and test signals
NOTES.md           implementation notes (libopus generation and updates, FLAC encoder design)
LICENSE            BSD license and upstream copyright notices
```

## Building

Any C99 compiler: GCC, Clang or MSVC, on any CPU.

```bash
gcc -O2 -o flapus flapus_cli.c -pthread -lm     # Linux, macOS (clang works the same)
cl /O2 flapus_cli.c                              # MSVC
```

- Never use `-ffast-math`. Fused multiply-add is turned off by a pragma in the header
  (GCC, Clang, MSVC); with another compiler, turn off floating point contraction
  yourself.
- The output is the same on every platform: same input and options, same bytes, from
  Windows on x86 to macOS on Apple Silicon. On 32-bit x86 that needs SSE2 arithmetic
  (`-msse2 -mfpmath=sse`, the default of w64devkit); with other float arithmetic the
  files are just as good, but not byte for byte the same. This holds for every output:
  Opus, FLAC and decoded WAV.
- On Windows, threads use the Win32 API; `-pthread` is only needed elsewhere.
- After changing anything in `src/` or `LICENSE`, regenerate the header first:

```bash
python tools/amalgamate.py
```

- The libopus code is part of `src/libopus.c` and so of `flapus.h`, and is compiled into
  flapus like the rest: building needs nothing else.

### Windows

With w64devkit, these flags give an exe that imports only `KERNEL32.dll` and
`msvcrt.dll` (so it also runs on older Windows versions) and is reproducible: the same
sources and devkit give the same exe, byte for byte, on any machine.

```bash
gcc -O2 -ffp-contract=off -msse2 -mfpmath=sse \
    -fno-ident -s -Wl,--no-insert-timestamp -Wl,--gc-sections -o flapus-windows-x86.exe flapus_cli.c
```

For x64, leave out `-msse2 -mfpmath=sse`. The x86 build needs a CPU with SSE2.

### Version

`flapus --version` shows the version, whether the Opus encoder is built in (with the
libopus version), the target and the compiler. The version is also `FLAPUS_VERSION` in
`flapus.h`.

## Command line

```bash
flapus [options] input [output]
flapus [options] --output-dir DIR input...
flapus -t input...
```

flapus detects the input format from the file content. The output format follows the
file extension (`.wav`, `.flac`, `.opus`) unless `--format wav|flac|opus` is given.
Without an output, a FLAC or Opus file is converted onto itself, FLAC to FLAC or Opus to
Opus (Opus is encoded again, so it loses a little quality each time). WAV input, stdin
and Ogg FLAC need an output. Options may also follow the file names, and `--` ends the
options (for a file name that starts with `-`). Options with a value may also be written
`--name=value`, as with flac (`--picture=cover.jpg`). An output folder that does not exist
is created, and removed again if the conversion fails.

With `--output-dir DIR`, every file name is an input, and each is converted into DIR under
its own name with the extension of the output format: `--format`, or else the input's
format (WAV input needs `--format`). A file that fails is reported (with its name), the
others are still converted, and flapus then exits with 1. Two inputs that would get the
same output name are not both written.

`-t` (`--test`) decodes every input without writing anything, as `flac -t` does, and shows
`ok` or the error for each: a FLAC MD5 that differs, damaged or missing frames, and also
damage that decoding otherwise passes over as opusdec does (Ogg pages with a wrong CRC,
missing pages, invalid Opus packets). flapus exits with 1 if a file is damaged.

```bash
flapus music.wav music.flac                   # FLAC subset file (level 5)
flapus --lax music.wav music.flac             # even smaller, outside the FLAC subset
flapus music.flac music.opus                  # FLAC -> Opus
flapus --bitrate 96 music.wav music.opus      # Opus at 96 kbit/s
flapus music.opus music.flac                  # Opus -> FLAC
flapus old.flac new.flac                      # recompress, tags and pictures are kept
flapus -f music.flac music.flac               # recompress in place
flapus --level 8 music.flac                   # the same without naming the output
flapus --rate 48000 music.opus music48k.wav
flapus --format flac --output-dir flac *.wav       # every WAV file into the folder flac
flapus -t *.flac *.opus                       # check files for damage
flapus --delete-input-file music.wav music.flac   # remove music.wav after success
flapus -T "ARTIST=Someone" -T "TITLE=Song" --picture cover.jpg music.wav music.flac
ffmpeg -i video.mkv -f wav - | flapus - audio.opus   # read from stdin
flapus --format wav music.flac - | lame - music.mp3  # write to stdout
```

`-` as input reads stdin, and `-` as output writes stdout; the output format is then
given with `--format`. stdout cannot seek back, so the headers are written once: a WAV
header gets the length from the source (the maximum if it is unknown, as for Opus
input), and the FLAC STREAMINFO has no MD5 and no frame sizes, like `flac` writing to
stdout.

While it works, flapus shows progress on stderr the way flac does:

```
music.wav: 42% complete, ratio=0.541
music.wav: wrote 3723033 bytes, ratio=0.704
```

The ratio is the output size against the input size as flac counts it: the PCM data
for WAV input, the file for FLAC and Opus input (not shown when that size is unknown,
as with stdin). Decoding shows only the percentage and ends with `done`.

**General options**

- `--format wav|flac|opus` sets the output format instead of the extension (needed
  for stdout).
- `--search N` looks for the start of the stream up to N KB into the input, for
  example an Opus stream inside an exe. The default is 64. Further in than the start,
  only a stream that passes closer checks counts: a WAV header, a FLAC STREAMINFO with
  plausible values, or an Ogg page with a correct CRC; the bytes before it are skipped.
  Such an input cannot be converted onto itself.
- `-f` or `--force` overwrites an existing output file. Without it flapus stops with an
  error, as `flac` does.
- `-s` or `--silent` turns the progress display off.
- `-h` or `--help` shows the options.
- `-v` or `--version` shows the version, whether the Opus encoder is built in (with the
  libopus version), and the target and compiler.
- `--delete-input-file` deletes the input file after a successful conversion. It is
  off by default, and nothing is deleted when an error occurs. It cannot be combined
  with stdin input, or with an output that is the input file itself.
- `--remove-tags` leaves the input's tags and pictures out of FLAC and Opus output,
  also the ReplayGain tags (so Opus output gets no gain from them). The tags flapus
  writes itself (the Opus encoder tags, a WAV channel mask) stay.
- `--discard-foreign-metadata` leaves out the foreign metadata: the chunks of a WAV file
  other than `fmt ` and `data` (such as `LIST`, `bext`, `cue ` or `id3 `). By default they
  are kept, the opposite of flac, where `--keep-foreign-metadata` keeps them. See "Foreign
  metadata" below.
- `--no-timestamp` leaves the output's times alone. By default the output gets the
  input's modification and access times, as with `flac`, and from FLAC to FLAC or Opus
  to Opus also its creation time (on Windows and macOS; Linux cannot set it).

The output is written to a temporary file next to it (`name.1a2b3c4d.tmp`), which
replaces the output file only when the conversion has succeeded. A failed conversion
leaves an existing file as it was, and a file can be converted onto itself, for example
to recompress a FLAC file in place. A FLAC file whose MD5 does not match is then left
unchanged; converted to another file, its output is written anyway. An output that is a
symbolic link or has several hard links is not replaced: the result is copied into the
file it links to, so the links stay. A device or pipe, such as `/dev/null`, a FIFO or
`NUL`, is written directly like stdout, also without `-f`.

**Tag options** (FLAC and Opus output)

- `-T NAME=VALUE` or `--tag NAME=VALUE` adds a tag, as with flac. It replaces the input's
  tags of the same name (in any case); several of the same name are all written. With an
  empty value (`-T COMMENT=`) the tag is not written, but still removes the input's tags of
  that name.
- `--tag-from-file NAME=FILE` adds a tag with the contents of FILE (such as lyrics). A
  UTF-8 byte order mark is left out; a file that is not UTF-8 is read as the ANSI code page
  on Windows and as Windows-1252 elsewhere.
- `--picture SPEC` adds a picture, with SPEC as with flac: just the file (a front cover,
  type 3), or `TYPE|MIME|DESCRIPTION|WIDTHxHEIGHTxDEPTH[/COLORS]|FILE`, where every field
  but FILE may be empty. The MIME type and the size are read from PNG, JPEG and GIF files.
  The input's pictures stay.
- Names are ASCII without `=`; values on the command line are UTF-8 (on Windows taken
  from the Unicode command line). `--remove-tags` removes only the input's tags.

**FLAC output options**

- `--level N` sets the effort: 0 (fastest) to 8 (smallest). The default is 5.
- `--lax` allows streams outside the FLAC subset: LPC order up to 32, Rice partition
  order up to 15 and blocks up to 16384 samples (32768 above 48 kHz). The files are
  valid FLAC and decode with libFLAC and FFmpeg, but some hardware players only support
  the subset. Bit depths other than 8, 12, 16, 20, 24 and
  32 and sample rates that a frame header cannot hold (such as 700 kHz) are outside the
  subset as well; without `--lax` they stop with an error, as with `flac`.
- `-V` or `--verify` decodes every frame again and compares it with the input, as
  `flac -V` does; a mismatch stops with an error. It is off by default and makes level 5
  about 20 % slower.
- `--no-seektable` leaves out the seek table (a point every 10 seconds by default).
- `--cuesheet FILE` stores a cue sheet (of one album in one file) as a `CUESHEET` block,
  with flac's rules: for CD audio (1-2 channels, 16 bits, 44.1 kHz) the times are
  `MM:SS:FF`, the lead-in is 2 s and the lead-out track 170; otherwise `MM:SS.ss` and sample
  numbers are also allowed. Errors give the line. It replaces a cue sheet of FLAC input and
  needs WAV or FLAC input (the length of Opus is not exact). Unlike flac, no seek points
  are added at the tracks.
- `--padding` reserves 8192 free bytes for later tag edits, `--padding N` N bytes. By
  default there is no padding.
- `--threads N` sets the number of encoder threads, at most 64. The default is 0, one
  per CPU (in the library, `threads` defaults to 1). The output does not depend on it.

**Sample format options** (WAV and FLAC output from any input, and Opus output from
Opus input)

- `--bits N` sets the output bits: 16, 24 or 32. The default is 16 from Opus and the
  input's bit depth otherwise.
  - More bits than the input has are exact.
  - Fewer bits are rounded. To 16 bits, opusdec's shaped dither is added, except while
    the dropped bits are all zero (16-bit audio in a 24-bit file comes back exactly).
    Once dither has started, it goes on to the end of the file.
  - From Opus, the decoded samples are soft-clipped first, as in opusdec. Above 16 bits
    they are rounded without dither; the rounding error is then far below audibility.
- `--float` writes 32-bit float samples (WAV only, or Opus again): from Opus exactly as
  decoded, without clipping; from integer input exact up to 24 bits.
- `--no-dither` uses plain rounding instead of shaped dither.

**Opus input options**

- `--rate N` sets the output rate. The default is the original input rate.

**Opus output options**

`--bitrate N` (kbit/s, default automatic), `--quality N` (0-10, default 6), `--vbr`,
`--cvbr`, `--hard-cbr`, `--music`, `--speech`, `--comp N`, `--framesize N` (2.5 to
120 ms), `--expect-loss N`, `--downmix-mono`, `--downmix-stereo`, `--no-phase-inv`,
`--padding` (512 free bytes after the tags for later tag edits, as opusenc reserves;
`--padding N` for N bytes; by default none) and `--serial N` (Ogg serial number,
default random).

With a fixed `--serial N`, the output depends only on the input and the options: same
input, same bytes, on every platform.

**The encoder and the decoder are libopus.** `src/libopus.c` is generated from the
libopus sources by `tools/gen_libopus.py`: the float encoder and decoder as they are,
with only the plain C code paths (no SIMD intrinsics, no run-time CPU detection), every
name prefixed and static, and what flapus does not use left out. Encoder and decoder
share one copy of the common code; `FLAPUS_NO_ENCODER` leaves out the rest. The sources
are from libopus `main`, usually ahead of the last release. The version, as
`git describe` names it (the last release tag, the number of commits since it and the
commit), is at the top of `src/libopus.c`, in `flapus --version` and in the vendor
string of Opus output.

Around the encoder, `src/enc_front.c` does what opusenc and libopusenc 0.3 do: reading,
downmix, resampling, LPC extension of the end, Ogg pages. It follows the current
opus-tools (git, November 2026): the last release, 0.2, dates from 2018, and opusenc has
changed since (frame sizes up to 120 ms, up to 750 kbit/s per channel, more than 8
channels downmixed to mono only, ReplayGain reference loudness in LUFS). Around the
decoder, `src/file_dec.c` does what opusfile and opusdec do: Ogg pages and links,
pre-skip and end trimming, output gain, resampling to the original rate, soft clipping
and dither.

- libm's `log`, `log10`, `exp`, `pow`, `sin`, `cos` and `acos` are not exactly
  specified, so their last bit differs between C libraries. flapus uses its own from
  fdlibm (`src/math.c`, at most 1 ulp, log10 2), which are plain double arithmetic and
  give the same results everywhere. `sqrt`, `floor`, `fabs` and `lrint` are exact in
  every C library.
- The output is byte-identical to opusenc and opusdec built the same way (plain C, no
  fused multiply-add, the same `src/math.c` functions); `tools/build_ref_opus_tools.sh`
  builds them from the opus, libopusenc, opusfile, opus-tools and libogg sources. An
  opusenc or opusdec built with SIMD (or with another libm) writes slightly different
  packets or samples of the same quality, because its sums are added in another order.
  With only the plain C code paths, encoder and decoder are about as fast as such tools,
  and the encoder is somewhat slower than one with SIMD.

### FLAC compression

The table compares file sizes with `flac -8 --no-padding --no-seektable` (flac 1.4.3),
both without padding and seek table. The material is the audio of the 64 files in
`subset/` of the IETF FLAC test files (<https://github.com/ietf-wg-cellar/flac-test-files>),
decoded with `flac -d`: "CD audio" is the 16-bit stereo files at 44.1 and 48 kHz
(32.5 MB as `flac -8`), "all" adds 8-24 bits, mono to 8 channels and 22-384 kHz (123 MB).

| Material | level 2 | level 5 (default) | level 8 | level 8 `--lax` |
|----------|--------:|------------------:|--------:|----------------:|
| CD audio | -0.49 % | -0.78 % | -0.89 % | -2.33 % |
| all | -0.63 % | -0.87 % | -1.02 % | -1.46 % |

With one thread on CD audio, level 2 takes about 1.5 times as long as `flac -8` and
level 5 a little over twice as long; level 8 takes about 6 times as long as level 5 for
about 0.1 % smaller files. Level 1 is about as large as `flac -8`, and level 0 about
0.7 % larger. Use `--level 8` when the last bytes matter more than time. The command
line tool uses every CPU by default.

flapus is slower than flac mainly because it searches more: variable block sizes (each
stretch of audio is costed in several block lengths before it is encoded) and several
coefficient precisions for the best predictor. The block size search alone gives about
0.4-1 %.

Above 48 kHz the encoder uses LPC orders up to 32 and blocks up to 16384 samples (both
within the subset there), and searches the block sizes on a coarser grid, which is 5-8
times faster for about the same size (see NOTES.md).

Like `flac`, flapus writes a seek table with a point every 10 seconds
(`--no-seektable` leaves it out). Padding is off by default, so the file holds nothing
but audio and metadata; `--padding` adds 8192 bytes, so tags and pictures can be added
later without rewriting the whole file. A `VORBIS_COMMENT` block is written only when
there are tags.

## Library use

In exactly one C file:

```c
#define FLAPUS_IMPLEMENTATION
#include "flapus.h"
```

Every other file just includes `flapus.h`. The declarations are C++-compatible; compile
the implementation as C. `flapus.h` is complete on its own: the license texts are at its
end.

File conversion, the same as the CLI:

```c
fl_options opt;
fl_options_init(&opt);              /* defaults: automatic Opus settings, FLAC level 5 */
opt.bitrate = 64000;                /* used for Opus output */
int err = fl_convert_file("in.flac", "out.opus", &opt);
```

Tags to add (`opt.tags`, `opt.ntags`, the same rules as `-T`; `METADATA_BLOCK_PICTURE=`
with a base64 FLAC picture block adds a picture) and `opt.discard_foreign` are explained in
`src/api.h`.

`fl_test_file(path, &opt)` checks a file as `-t` does; `opt.strict` makes the damage that
decoding passes over an error in the other functions too.

Audio in memory (any input format, WAV/FLAC/Opus output):

```c
fl_audio a;                                   /* interleaved int samples, a.bits bits */
err = fl_read_audio("in.opus", NULL, &a);
err = fl_write_audio("out.flac", &a, NULL);   /* format from the extension or opt->format */
fl_audio_free(&a);
```

Step by step, for players and long files: `fl_reader` decodes any input in pieces and
can seek (exact for WAV and FLAC; Opus restarts 80 ms early, as opusfile does), and
`fl_writer` writes WAV, FLAC or Opus in pieces:

```c
fl_reader *r = fl_reader_open("in.flac", NULL, &err);    /* or _open_memory, _open_io */
fl_info info;
fl_reader_info(r, &info);                               /* channels, rate, bits, frames */
fl_reader_seek(r, 30*(long long)info.rate);              /* to 0:30 */
int got = fl_reader_read(r, pcm, 4096);                  /* frames; 0 at the end */
fl_reader_close(r);

fl_writer *w = fl_writer_open("out.flac", &info, NULL, &err);
fl_writer_write(w, pcm, got);
err = fl_writer_close(w);                                /* finishes the file */
```

Every path function has an `_io` variant with read/write/seek callbacks (`fl_io`), for
memory, archives or network streams.

FLAC frames, with the block sizes up to the caller (for example for streaming):

```c
fl_flac_frame_encoder *fe = fl_flac_frame_encoder_create(2, 44100, 16, NULL, &err);
int bytes = fl_flac_frame_encode(fe, pcm, 4096, frame, sizeof(frame));
fl_flac_frame_encoder_streaminfo(fe, info34);            /* 34 bytes for STREAMINFO */
fl_flac_frame_decoder *fd = fl_flac_frame_decoder_create(info34, &err);
got = fl_flac_frame_decode(fd, frame, bytes, pcm, 65535, &used);
```

Opus packets (48 kHz interleaved float):

```c
fl_opus_encoder *enc = fl_opus_encoder_create(channels, &opt, &err);
int n = fl_opus_encoder_frame_size(enc);               /* samples per channel per packet */
int len = fl_opus_encode_float(enc, pcm, packet, sizeof(packet));

int family, streams, coupled; unsigned char map[255];
fl_opus_encoder_layout(enc, &family, &streams, &coupled, map);
fl_opus_ms_decoder *dec = fl_opus_ms_decoder_create(48000, channels, streams, coupled, map, &err);
int got = fl_opus_ms_decode_float(dec, packet, len, out, 5760); /* len 0 = packet loss concealment */
```

All functions return a negative `FL_ERR_*` code on error, and `fl_error_text()` gives a
short description of it. Options outside their documented range give `FL_ERR_BAD_ARG`.
The command line tool checks every value and names the option that is wrong. See the
comments in `src/api.h` (the top of `flapus.h`) for the full API.

Paths are UTF-8 on Windows: a path that is valid UTF-8 is opened with `_wfopen`, so
file names outside the ANSI code page work. Any other path, such as an ANSI `argv`
string, goes to `fopen` unchanged. The path `-` is stdin or stdout, as on the command
line. The command line tool takes its arguments from the UTF-16 command line as UTF-8,
and writes its messages to a console as UTF-16, so names such as `æøå.flac` show correctly.

### Platforms

- **FLAC and all decoders**: portable C99. Threads use the Win32 API on Windows and
  pthreads elsewhere. Define `FLAPUS_NO_THREADS` to build without threads. On x86 the
  FLAC encoder uses SSE2 when the compiler targets it (always on x86-64, with `-msse2` on
  32-bit), and AVX2 as well when the CPU has it (checked at run time, so the program
  still runs on older CPUs; define `FLAPUS_NO_AVX2` to leave it out). The output is the
  same either way.
- **Opus encoder**: portable C99 as well (libopus, see above), on every compiler and
  CPU. Define `FLAPUS_NO_ENCODER` to leave it out; `FLAPUS_HAVE_ENCODER` tells whether
  it is there.
- **Same bytes everywhere**: the Opus encoder and decoder and the resamplers use the
  math functions of `src/math.c` instead of libm, so neither encoded nor decoded files
  depend on the platform.

## Supported formats

**Input**

- **WAV**: 8/16/24/32-bit PCM or 32-bit float, `WAVE_FORMAT_EXTENSIBLE` with
  valid-bits, sample rates up to 1048575 Hz (the FLAC limit). RF64/BW64 and Sony Wave64
  files (above 4 GB) are read as well.
- **FLAC**: any bit depth from 4 to 32 bits, 1-8 channels, fixed or variable block
  size. Ogg FLAC and leading ID3v2 tags are accepted. The MD5 is checked, and a
  mismatch is reported as `FL_ERR_CHECKSUM`. A file that ends before the length in its
  STREAMINFO is reported as damaged (`FL_ERR_BAD_FILE`), also without an MD5; a file
  with more samples is decoded to its end (`flac -d` stops at the length). Streams
  whose channel count, bit depth or sample rate changes between frames are not
  supported (`FL_ERR_UNSUPPORTED`); if the first frame already differs from the
  STREAMINFO, the file is reported as damaged.
- **Ogg Opus**: channel mapping families 0, 1, 2 and 255 with up to 255 channels (FLAC
  output holds at most 8), chained and multiplexed files.
- A stream that does not start the file is found up to 64 KB in (`--search`).
- Ogg files are read page by page, so memory use does not grow with the file size (from
  stdin they are first read into memory, since they are scanned twice). Pages with a wrong
  CRC are skipped, and a packet that a missing page cuts is dropped, as with libogg.

**FLAC output**

- FLAC takes integer PCM only, from 4 to 32 bits and 1-8 channels; float WAV input needs
  `--bits`. Bit depths other than 8, 12, 16, 20, 24 and 32 need `--lax` (or `--bits`).
  32-bit audio gets LPC and stereo decorrelation (33-bit side channel) like any other
  bit depth.
- WAV input gives tags too: from a `LIST/INFO` chunk (with the names ffmpeg maps: `INAM`
  TITLE, `IART` ARTIST, `IPRD` ALBUM, `ICRD` DATE, ...; text that is not UTF-8 is read as
  Windows-1252) and from an ID3v2.3 or 2.4 chunk (`id3 `), with the names Picard maps
  (TXXX by its description, comments without a description, lyrics and pictures). ID3 wins
  where both have a name; "3/12" becomes TRACKNUMBER and TOTALTRACKS (DISCNUMBER and
  TOTALDISCS). Chunks after the samples are read only from a file, not from stdin.
- Tags and pictures carry over between FLAC and Opus:
  - FLAC pictures become `METADATA_BLOCK_PICTURE` comments in Opus, and back.
  - On Opus → FLAC the Opus encoder tags are dropped.
  - On FLAC → FLAC, `APPLICATION` and `CUESHEET` blocks are also kept.
  - A FLAC metadata block holds at most 16 MB: tags or a picture that do not fit stop
    the conversion with an error (`FL_ERR_TOO_LARGE`) instead of being dropped.
    `--remove-tags` leaves them out.
- Foreign metadata (see below) is kept in `APPLICATION` blocks.

**Opus output**

- Every input can be encoded, including FLAC, at sample rates from 100 Hz up, as with
  opusenc. Unusual
  rates above about 200 kHz that would need a resampling table of more than 2^24 entries
  (64 MB) are refused.
- FLAC ReplayGain tags become the OpusHead output gain and `R128_TRACK_GAIN`.
- Surround: family 1 is used for 3-8 channels, family 255 above that.

**WAV output**

- From Opus: 16-bit at the original rate (`--bits`, `--float` and `--rate` change that),
  `WAVE_FORMAT_EXTENSIBLE` for 3-8 channel surround and above 16 bits.
- From FLAC: the original bit depth (`--bits` and `--float` change that), with flac's
  header (`WAVE_FORMAT_EXTENSIBLE` above 2 channels or 16 bits).
- Above 4 GB of samples the file is RF64 (EBU Tech 3306), which ffmpeg, Audacity and
  most editors read. When the length is not known in advance (a WAV stream on stdin), the
  header becomes RF64 at the end if needed.

**Foreign metadata**

The chunks of a WAV file besides `fmt ` and `data` are kept by default, so that
WAV → FLAC → WAV gives back the same file, byte for byte:

- In FLAC they are stored as flac `--keep-foreign-metadata` stores them: one `APPLICATION`
  block `riff` per chunk in file order (Wave64: `w64 `), so `flac -d --keep-foreign-metadata`
  can restore them as well, and flapus restores the ones that flac stored.
- A WAV file with only `fmt ` and `data` (and `ds64`) gets no such blocks.
- WAV output (from WAV or FLAC) gets the chunks back in their places, and the original
  `fmt ` chunk when it still describes the samples (otherwise flapus writes its own, for
  example after `--bits`). Wave64 and AIFF blocks stay in FLAC only.
- Chunks after the samples are read only from a file, not from stdin.
- Opus output cannot hold them. `--discard-foreign-metadata` leaves them out everywhere,
  also from FLAC to FLAC.
- A chunk above 16 MB does not fit in a FLAC block and stops the conversion
  (`FL_ERR_TOO_LARGE`), as with flac.

**Not supported**

- AIFF and raw input.
- Ogg FLAC output.
- Ambisonics Opus encoding and Opus mapping family 3 decoding.

## Verification

The checks in `test/` compare flapus with the established tools (opusenc, opusdec,
flac). The opusenc and opusdec to compare with are the ones that
`tools/build_ref_opus_tools.sh` builds (see the Opus output options); pass them in the
`OPUSENC` and `OPUSDEC` variables. The scripts run
`../flapus` (`FLAPUS` names another binary, such as `../flapus-windows-x64.exe`) and
`python3` or `python` (`PYTHON` names another interpreter).

- The Opus test signals are not part of the repository. `grid.sh`, `run_dec.sh`,
  `make_ext.py` and `run_flac_opus.sh` need 20-second WAV clips in `test/`: `st44.wav`
  (16-bit stereo, 44.1 kHz), `st48.wav` (48 kHz), and `mono44.wav`, `mono16.wav`,
  `mono8.wav` (mono at 44.1, 16 and 8 kHz). Run `python make_ext.py` in `test/` first to
  build `ext/`. `run_flac.sh` generates its own inputs.
- `grid.sh` (uses `run_cmp.sh`): 116 Opus encoder cases, compared with opusenc; all
  give byte-identical audio packets.
  - Covers bitrates 6-600 kbit/s, frame sizes 2.5-120 ms, VBR/CVBR/CBR, complexity,
    SILK/hybrid/CELT, mono/stereo, 8-96 kHz input, 8/24-bit input, all options, and
    3-12 channel surround.
  - `make_ext.py` builds the extra inputs. The `OPUSENC` variable selects the opusenc
    binary.
- `run_flac_opus.sh`: FLAC → Opus, compared with opusenc reading the same FLAC file
  (this needs an opusenc built with libFLAC).
  This covers flac- and flapus-made files, 8-24 bit, 3-8 channels, 96 kHz and the
  ReplayGain rules.
- `run_flac.sh`: 39 edge cases (`make_flac_cases.py`) at levels 0, 3, 8 and `--lax`.
  - Every file passes `flac -t`.
  - Both flapus and `flac -d` decode every sample back exactly.
  - The cases cover 1 to 70000 samples, silence, noise, full scale, 8/12/16/18/20/24/32
    bits, 3-8 channels, and rates from 8 kHz to 700 kHz.
  - 18 bits and 700 kHz are outside the subset: without `--lax` the encoder must refuse
    them.
- The FLAC decoder gives byte-identical WAV files to `flac -d` on 88 files encoded with
  different flac settings (`-0` to `-8ep`, `--lax -l 32 -b 16384`, block size 16 to
  65535) and on the 64 files in `subset/` of the IETF FLAC test files. FFmpeg decodes
  flapus FLAC files exactly as well.
- `run_dec.sh`: 13 Opus files (SILK, hybrid and CELT, 6-256 kbit/s, 2.5-120 ms, in-band
  FEC, 8-96 kHz, 5.1 and 7.1), each decoded with opusdec and with flapus to 16 bits with
  and without dither, to float, at 48 kHz and at 22.05 kHz; all 65 give identical samples.
- `test/api`: a two-file program using only the public API. It also checks that reading
  in pieces, after seeks, from memory and through callbacks gives the same samples as
  `fl_read_audio()`, that `fl_writer` and `fl_convert_io()` give the same files as the
  path functions, that FLAC frames round-trip, and that a FLAC stream behind other data
  is found.
- `test/math.c`: the `src/math.c` functions against libm's long double versions at
  200000 arguments each, plus large arguments of `sin`/`cos` (up to 2^1024, among them
  the double closest to a multiple of pi/2) and the special values of C99 Annex F. Where
  libm reduces large arguments of `sinl` and `cosl` inexactly (MinGW uses x87 `fsin` and
  `fcos`), the test reduces the arguments up to 2^30 itself and checks larger ones by
  `sin(1e22)` only.
- `test/bitreader.c`: unary codes that end exactly on the last bit of a full 64-bit
  cache. Such a code used to shift the cache by 64 (undefined in C; on x86 the bit
  stayed put), which flipped a bit 64 positions later. A real FLAC file with a Rice
  parameter of 3 and quotients up to 76 decoded wrongly because of it, and its MD5
  check failed. libFLAC decodes the same file correctly. On a 3179-file speech
  corpus that one file was the only one affected.
- The builds for x86 (32- and 64-bit), ARM64, GCC, Clang and MSVC give the same Opus
  packets, the same FLAC files and the same decoded files.
