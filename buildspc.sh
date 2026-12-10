#!/bin/bash
set -euo pipefail

psampler_root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
spc_root=/home/lotus/CLionProjects/pcg729
source_path=${SOURCE_PATH:-$spc_root/source}
buildroot_path=${BUILD_ROOT_PATH:-$spc_root/buildroot}

if [[ ! -v PSAMPLER_AMD_PACKAGE && -d $psampler_root/amd-native-final ]]; then
  PSAMPLER_AMD_PACKAGE=$psampler_root/amd-native-final
fi
if [[ -n ${PSAMPLER_AMD_PACKAGE:-} ]]; then
  PSAMPLER_AMD_PACKAGE=$(realpath -e -- "$PSAMPLER_AMD_PACKAGE")
  if [[ $PSAMPLER_AMD_PACKAGE == *[!A-Za-z0-9/_.-]* || ! -f $PSAMPLER_AMD_PACKAGE/lib/libamd_native.a ]]; then
    printf 'Invalid native AMD package directory: %s\n' "$PSAMPLER_AMD_PACKAGE" >&2
    exit 1
  fi
  export PSAMPLER_AMD_PACKAGE
  case ${SPC_LIBC:-musl} in
    musl) ;;
    glibc)
      # Keep glibc objects and archives out of the default musl cache.
      source_path="$spc_root/source-amd-glibc"
      buildroot_path="$spc_root/buildroot-amd-glibc"
      export SOURCE_PATH="$source_path" BUILD_ROOT_PATH="$buildroot_path"
      export CC="${CC:-gcc}" CXX="${CXX:-g++}" AR="${AR:-ar}" LD="${LD:-ld}"
      export SPC_CMD_VAR_PHP_MAKE_EXTRA_LDFLAGS_PROGRAM='-all-static -Wl,-O1'
      ;;
    *)
      printf 'The frozen native AMD supports musl or glibc on Linux x86-64.\n' >&2
      exit 1
      ;;
  esac
  # SPC overrides configure's EXTRA_LIBS at make time.
  extra_libs=${SPC_CMD_VAR_PHP_MAKE_EXTRA_LIBS:-}
  amd_archive="$source_path/php-src/ext/psampler/.amd-embedded-build/libamd_embedded.a"
  export SPC_CMD_VAR_PHP_MAKE_EXTRA_LIBS="${extra_libs:+$extra_libs }$amd_archive -lstdc++ -lm -pthread"
fi
cd "$spc_root"
# bin/spc del-download psampler
rm -rf "$source_path/php-src/ext/psampler"
rm -rf "$source_path/php-src/ext/swoole"
# bin/spc download psampler
rsync -a --exclude='/.git/' --exclude='/.idea/' --exclude='/cmake-build-debug/' \
  --exclude='/amd-native-final/' \
  --exclude='/bench/fixtures/' --exclude='/bench/results/' --exclude='__pycache__/' \
  --exclude='/php' --exclude='/php_pcm_shared' --exclude='/bf' \
  --exclude='/monoToStereoGo' --exclude='/mono_to_stereocpp' \
  --exclude='/pcm_benchmark_c' --exclude='/pcm_benchmark_go' \
  --exclude='/voice_benchmark_go' --exclude='/voice_benchmark_go_debug' \
  --exclude='/perf*.data' --exclude='/perf*.data.*' --exclude='/perf*-flat.txt' \
  "$psampler_root/" "$spc_root/downloads/psampler/"

bin/spc build --build-cli "psampler,swoole" --no-strip --enable-zts
"$buildroot_path/bin/php" -v
"$buildroot_path/bin/php" --ri psampler

cp "$buildroot_path/bin/php" "$psampler_root/"
