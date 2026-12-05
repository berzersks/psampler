#!/bin/bash
set -euo pipefail

cd /home/lotus/CLionProjects/pcg729/
# bin/spc del-download psampler
rm -rf source/php-src/ext/psampler
rm -rf source/php-src/ext/swoole
# bin/spc download psampler
rsync -a --exclude='/.git/' --exclude='/.idea/' --exclude='/cmake-build-debug/' \
  --exclude='/bench/fixtures/' --exclude='/bench/results/' --exclude='__pycache__/' \
  --exclude='/php' --exclude='/php_pcm_shared' --exclude='/bf' \
  --exclude='/monoToStereoGo' --exclude='/mono_to_stereocpp' \
  --exclude='/pcm_benchmark_c' --exclude='/pcm_benchmark_go' \
  --exclude='/voice_benchmark_go' --exclude='/voice_benchmark_go_debug' \
  --exclude='/perf*.data' --exclude='/perf*.data.*' --exclude='/perf*-flat.txt' \
  /home/lotus/projetos/psampler/ /home/lotus/CLionProjects/pcg729/downloads/psampler/

bin/spc build --build-cli "psampler,swoole" --no-strip --enable-zts
buildroot/bin/php -v
buildroot/bin/php --ri psampler

cp buildroot/bin/php /home/lotus/projetos/psampler
