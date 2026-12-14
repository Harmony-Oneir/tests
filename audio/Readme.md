# audio_probe

Сквозная проверка воспроизведения звука на стенде: генерирует синусоиду и отдаёт её через
`AudioRenderer` (`libaudio_client`) — тот же путь, что у приложений:
клиент → `audio_server` (SA 3001) → `audio_policy` (SA 3009, выбор устройства) → HAL
(`audio_host`, ALSA) → `snd_hda_intel` → динамик.

Запуск: `audio_probe [частота_Гц=440] [секунды=2]` — S16LE, стерео, 44100 Гц, ~-12 dBFS,
поток `STREAM_USAGE_MUSIC`.

Сборка и заливка:
- `ninja -C out/oneir oneir/tests/audio:audio_probe -w dupbuild=warn`
- `hdc file send <out>/audio_probe /data/local/tmp/ ; chmod 755`

Результат:
- `OK started ... / done: N frames` и слышен тон — весь стек работает;
- `FAIL Create` / `FAIL Start` — не отвечает `audio_server`/`audio_policy`
  (`hidumper -ls`: AudioDistributed, AudioPolicyService) или нет устройства вывода
  (`hidumper -s 3009 -a '-d'`);
- `FAIL Write` — поток создан, но HAL не открыл PCM (лог `audio_host`, `/proc/asound/card0/pcm0p/sub0/status`);
- вывод без ошибок, но тишина — данные дошли до ALSA, проблема в кодеке: микшер
  (`Speaker Playback Switch`), усилитель (EAPD), неверный пин.
