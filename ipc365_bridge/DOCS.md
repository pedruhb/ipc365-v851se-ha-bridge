# IPC365 3-Lens Camera Bridge — Add-on Documentation

## Quick Setup (English)

1. Go to the **Configuration** tab and set **`camera_target`** to your camera's local IP (e.g. `192.168.1.50:5555`).
2. Leave **`mqtt_auto: true`** if you have the official **Mosquitto broker** add-on installed — all **28 entities** (White LED dimmer, IR LED, IR-Cut, PTZ controls, motion sensor, LDR, temperatures, FPS, RAM, SD) will be registered automatically via MQTT Auto-Discovery!
3. Start the add-on and click **Open Web UI** (or enable **Show in sidebar**) to watch all 3 lenses live with audio and PTZ controls.
4. Add the 3 live video streams to Home Assistant (**go2rtc** or **Generic Camera**):
   - `http://127.0.0.1:8088/stream/cam0.ts` (Main / PTZ lens)
   - `http://127.0.0.1:8088/stream/cam1.ts` (Lens 2)
   - `http://127.0.0.1:8088/stream/cam2.ts` (Lens 3)
   - Audio (for `go2rtc`): `ffmpeg:http://127.0.0.1:8088/stream/audio.alaw#input=alaw#raw=-ar 8000 -ac 1#audio=pcma`
   - Snapshots (built-in FFmpeg): `http://127.0.0.1:8088/snapshot/cam0.jpg` (`cam1.jpg`, `cam2.jpg`)

---

## Configuração Rápida (Português)

1. Na aba **Configuração**, informe em **`camera_target`** o IP local da sua câmera (ex.: `192.168.1.50:5555`).
2. Deixe **`mqtt_auto: true`** se já usa o add-on **Mosquitto broker** — todas as **28 entidades** (LED Branco dimmer, IR, IR-Cut, PTZ, movimento, LDR, temperatura, FPS, RAM, SD) aparecem sozinhas em *Configurações → Dispositivos e Serviços → MQTT*!
3. Inicie o add-on e clique em **Abrir Interface Web** (ou ative **Mostrar na barra lateral**) para ver as 3 lentes ao vivo com áudio e controle PTZ.
4. Adicione as 3 câmeras no Home Assistant (**go2rtc** ou **Generic Camera**) usando:
   - `http://127.0.0.1:8088/stream/cam0.ts` (Lente Principal / PTZ)
   - `http://127.0.0.1:8088/stream/cam1.ts` (Lente 2)
   - `http://127.0.0.1:8088/stream/cam2.ts` (Lente 3)
   - Snapshots JPEG: `http://127.0.0.1:8088/snapshot/cam0.jpg` (`cam1.jpg`, `cam2.jpg`)
