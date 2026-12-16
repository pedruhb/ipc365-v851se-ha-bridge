# IPC365 3-Lens Camera Bridge — Add-on Documentation

> 📖 **Guia completo passo a passo (Add-on + Integração HACS + Múltiplas Câmeras + Dashboard + Troubleshooting):** [docs/SETUP_HOME_ASSISTANT.md](https://github.com/pedruhb/ipc365-v851se-ha-bridge/blob/main/docs/SETUP_HOME_ASSISTANT.md)

## Quick Setup (English)

1. Go to the **Configuration** tab and add your camera(s) under **`cameras`** (`name` + `target`, e.g. `192.168.1.50:5555`).
2. Start the add-on and click **Open Web UI** (or enable **Show in sidebar**) to watch all 3 lenses live with audio and PTZ controls.
3. **Recommended — Native Integration (Auto-creates all 3 live cameras + controls + sensors in ONE device!):**
   - Install **IPC365 3-Lens Camera Bridge** via HACS (Custom Repository → Integration: `https://github.com/pedruhb/ipc365-v851se-ha-bridge`) or copy `custom_components/ipc365_bridge` to `/config/custom_components/` and restart Home Assistant.
   - Go to **Settings → Devices & Services → Add Integration → IPC365 3-Lens Camera Bridge**, keep `http://127.0.0.1:8088` and leave the token blank.
   - *(Tip: set `mqtt_auto: false` in the add-on configuration if you use the native integration so controls/sensors are not duplicated.)*
4. **Alternative — MQTT + Manual Streams (go2rtc / Generic Camera):**
   - Leave **`mqtt_auto: true`** if you use the official **Mosquitto broker** add-on — all **28 control & sensor entities** register automatically.
   - Add the 3 live video streams via:
     - `http://127.0.0.1:8088/stream/cam0.ts` (Main / PTZ lens)
     - `http://127.0.0.1:8088/stream/cam1.ts` (Lens 2)
     - `http://127.0.0.1:8088/stream/cam2.ts` (Lens 3)
     - Audio (for `go2rtc`): `ffmpeg:http://127.0.0.1:8088/stream/audio.alaw#input=alaw#raw=-ar 8000 -ac 1#audio=pcma`
     - Snapshots (built-in FFmpeg): `http://127.0.0.1:8088/snapshot/cam0.jpg` (`cam1.jpg`, `cam2.jpg`)

### Multiple Cameras (2+ Cameras in One Add-on)
Add extra cameras in the **Configuration** tab under **`cameras`** (YAML mode or UI):
```yaml
cameras:
  - name: "Câmera Frente"
    target: "192.168.1.50:5555"
  - name: "Câmera Quintal"
    target: "192.168.1.51:5555"
```
- Ports are assigned automatically starting at `8088` (`http://127.0.0.1:8088`, `http://127.0.0.1:8089`, `http://127.0.0.1:8090`, ...) — or you can set an explicit `http_port` per camera.
- Each camera runs with its own isolated ADB server port (`5037`, `5038`, ...), data folder, and MQTT topic/node ID.
- In the **Native Integration**, simply add **IPC365 3-Lens Camera Bridge** once per camera URL (`http://127.0.0.1:8088`, `http://127.0.0.1:8089`, etc.).

---

## Configuração Rápida (Português)

1. Na aba **Configuração**, adicione sua(s) câmera(s) na lista **`cameras`** (`name` + `target`, ex.: `192.168.1.50:5555`).
2. Inicie o add-on e clique em **Abrir Interface Web** (ou ative **Mostrar na barra lateral**) para ver as 3 lentes ao vivo com áudio e controle PTZ.
3. **Recomendado — Integração Nativa (Cria automaticamente as 3 câmeras ao vivo + controles + sensores no MESMO dispositivo!):**
   - Instale a integração **IPC365 3-Lens Camera Bridge** pelo HACS (Repositório Personalizado → Integração: `https://github.com/pedruhb/ipc365-v851se-ha-bridge`) ou copie `custom_components/ipc365_bridge` para `/config/custom_components/` e reinicie o Home Assistant.
   - Vá em **Configurações → Dispositivos e Serviços → Adicionar Integração → IPC365 3-Lens Camera Bridge**, mantenha `http://127.0.0.1:8088` e deixe o Token em branco.
   - *(Dica: ao usar a integração nativa, você pode desativar `mqtt_auto: false` no Add-on para não duplicar o dispositivo.)*
4. **Alternativa — MQTT + Streams Manuais (go2rtc / Generic Camera):**
   - Deixe **`mqtt_auto: true`** se já usa o add-on **Mosquitto broker** — todas as **28 entidades de controle e sensores** aparecem em *Configurações → Dispositivos e Serviços → MQTT*.
   - Adicione as 3 câmeras manualmente usando:
     - `http://127.0.0.1:8088/stream/cam0.ts` (Lente Principal / PTZ)
     - `http://127.0.0.1:8088/stream/cam1.ts` (Lente 2)
     - `http://127.0.0.1:8088/stream/cam2.ts` (Lente 3)
     - Snapshots JPEG: `http://127.0.0.1:8088/snapshot/cam0.jpg` (`cam1.jpg`, `cam2.jpg`)

### Múltiplas Câmeras (2 ou mais câmeras no mesmo Add-on)
Na aba **Configuração**, adicione todas as suas câmeras na lista **`cameras`**:
```yaml
cameras:
  - name: "Câmera Frente"
    target: "192.168.1.50:5555"
  - name: "Câmera Quintal"
    target: "192.168.1.51:5555"
```
- As portas HTTP são atribuídas automaticamente a partir de `8088` (`http://127.0.0.1:8088`, `http://127.0.0.1:8089`, `http://127.0.0.1:8090`, ...) — ou você pode definir `http_port` manualmente em cada item.
- Cada câmera roda isolada com sua própria porta de servidor ADB (`5037`, `5038`, ...), pasta de dados e tópico/ID MQTT.
- Na **Integração Nativa**, basta clicar em **Adicionar Integração → IPC365 3-Lens Camera Bridge** uma vez para cada porta (`http://127.0.0.1:8088`, `http://127.0.0.1:8089`, etc.).
