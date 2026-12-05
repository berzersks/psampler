#!/usr/bin/env bash
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
build_dir=${1:-"$repo/cmake-build-debug/fingerprint-real"}
php_config=${PHP_CONFIG:-php-config8.5}
phpize=${PHPIZE:-phpize8.5}
php_cli=$("$php_config" --php-binary)
mkdir -p "$build_dir"
build_dir=$(cd "$build_dir" && pwd)
[[ "$build_dir" != "$repo" ]]
cp "$repo"/*.{c,h,inc} "$repo/config.m4" "$build_dir/"
cd "$build_dir"
exec > >(tee build-real.log) 2>&1
"$phpize"
CFLAGS="${CFLAGS:--O3 -g -march=native -ffp-contract=off}" ./configure \
    --with-php-config="$(command -v "$php_config")" --enable-psampler
make -j"${JOBS:-4}"
printf '#!/usr/bin/env bash\nexec %q -n -d extension=%q "$@"\n' "$php_cli" "$build_dir/modules/psampler.so" >php
chmod +x php
./php -r 'echo json_encode((new AcousticFingerprintDatabase())->stats()), PHP_EOL;'
sha256sum "$build_dir/modules/psampler.so"
