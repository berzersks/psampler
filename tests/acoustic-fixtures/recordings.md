# External recordings

Keep recordings in their original archive; do not commit duplicate private audio.

* rec2.wav: use the archived PCM16 mono 48 kHz recording. In the local
  libspech checkout it is `extra/acoustic-lab/audio/0bb831b3c655-rec2.wav`.
  SHA-256 `406ea08ef425e7e1ce7b11bb7c950f9e1a62b843e542d4a3bf14875619426f40`.
* rec_postal.wav: `/home/lotus/projetos/libspech/rec_postal.wav`, PCM16 mono 8000 Hz.

Verify the source hash, then write a separate 8 kHz copy.

```sh
sha256sum /path/to/archived/rec2.wav
ffmpeg -v error -i /path/to/archived/rec2.wav -ar 8000 -ac 1 -c:a pcm_s16le /tmp/rec2-8k.wav
```

Run the regressions with psampler loaded.

```sh
php -d extension="$PWD/modules/psampler.so" tests/rec2_regression.php /tmp/rec2-8k.wav
php -d extension="$PWD/modules/psampler.so" tests/rec_postal_regression.php /path/to/rec_postal.wav
```

Set `PSAMPLER_REC2_8K=/tmp/rec2-8k.wav` to enable `rec2.phpt`.
This fixture is optional in portable CI, mandatory for acoustic changes where available.
The test prepends silence to preserve the short initial pulse, checks chunk equality,
and shifts isolated recorded attacks through every sample phase of a 20 ms frame.
