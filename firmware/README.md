# IPC365-CFW v1.0.0 — Custom Firmware Nativo para Allwinner V851SE (3 Lentes)

> Desenvolvido por **Pedro Henrique ([@pedruhb](https://github.com/pedruhb))** · Repositório oficial: [github.com/pedruhb/ipc365-v851se-ha-bridge](https://github.com/pedruhb/ipc365-v851se-ha-bridge) · Suporte a **Atualização Automática via GitHub Releases** (desativável no painel).

Firmware local completo e **100% seguro contra brick** que roda **diretamente dentro da câmera** (`ARMv7 Cortex-A7 · musl 1.1.24 · Tina Linux 4.9.191`), consumindo menos de **1 MB de RAM** e dispensando PC ligado, Docker ou Add-on bridge.

---

## Interface Web (`IPC365-CFW v1.0.0`)

| Visão Geral · 3 Lentes Ao Vivo, PTZ & Iluminação | Gráficos em Tempo Real & Logs |
| :---: | :---: |
| ![Visão Geral e PTZ](../docs/screenshots/01-live-ptz.jpg) | ![Gráficos e Logs](../docs/screenshots/02-charts-logs.jpg) |

| Calendário de Gravações, Player MP4 & Privacidade | Segurança, GitHub OTA, Modo Enxuto & Imagem/Wi-Fi |
| :---: | :---: |
| ![Gravações e SD](../docs/screenshots/03-recordings-calendar.jpg) | ![Segurança e Integrações](../docs/screenshots/04-security-integrations.jpg) |

<details>
<summary><b>Guia Home Assistant Integrado & Referência API/ONVIF</b> (clique para ver)</summary>

![Guia Home Assistant](../docs/screenshots/05-home-assistant-guide.jpg)

</details>

---

## Recursos Inclusos (Tudo Rodando na Câmera)

| Módulo | Endereço / Porta | O que faz |
| :--- | :--- | :--- |
| **Painel Web Pro (5 Abas + Help `?`)** | `http://<IP>/` (`:80`) | Login protegido (`admin`/`ipc365`), Ao Vivo HTML5 das 3 lentes (zoom 1×–4×), Áudio ao vivo HTTP, Calendário + Player MP4, Gráficos (Temp/FPS/CPU Real %/RAM/LDR), Logs, **Botões `?` de ajuda em cada card** e Guia Home Assistant integrado |
| **RTSP Direto (3 Lentes + Áudio)** | `rtsp://<IP>:554/cam0`, `/cam1`, `/cam2` | H.264 1080p + G.711 A-law (TCP Interleaved e UDP), **frame pacing suave**, senha opcional |
| **Ao Vivo HTML5 (fMP4 + Áudio)** | `/stream/cam0..2.mp4` · `/stream/audio.alaw` | Muxer fMP4 em C zero-transcode + áudio G.711 A-law WebAudio — funciona em qualquer navegador sobre HTTP comum |
| **Calendário, Player & Limpeza SD** | `/api/recordings`, `/api/play`, `/api/recordings/purge` | Calendário mensal + linha de 24h, assiste gravações `.264` em MP4 real (troca de lente, seek, 0.5×–4×), download `.mp4` e limpeza segura (sem tocar no CFW) |
| **ONVIF Profile S + PTZ + 12 Presets** | `http://<IP>/onvif/device_service` | WS-Discovery (`UDP 3702`), 3 perfis (`Profile_cam0..2`), `ContinuousMove`, `RelativeMove`, `Stop`, `GetPresets`, `SetPreset`, `GotoPreset`, `RemovePreset`, `GotoHomePosition` |
| **PTZ Alta Precisão + 12 Presets + Calibração** | `/api/ptz`, `/api/ptz/presets`, `/api/ptz/calibrate` | Leitura direta do contador de 13 bits do chip `TMI8150B` (zero deriva em cliques rápidos ou segurar botão), passo padrão `100`, 12 presets, calibração nos batentes físicos, persistência no SD e Patrulha |
| **Alto-Falante: Interfone, Volume, Sirene & WAV** | `/api/siren`, `/api/audio/volume`, `/api/audio/play`, `/api/audio/wav` | Interfone *Segurar p/ Falar*, volume 0–100%, sirene de alarme, campainha/alertas nativos e upload WAV/PCM via ALSA `dmix` |
| **Imagem, Relógio, Modo Enxuto & Wi-Fi** | `/api/image_cfg`, `/api/zrt_lean`, `/api/time`, `/api/wifi` | Inverter 180° (teto), WDR Contraluz, Anti-Flicker **60 Hz** (Brasil) / 50 Hz, ganho mic, **Modo Enxuto do `zrt_app`** (desliga IA/auto-calibração 2h), sincronia de relógio sem internet e troca de Wi-Fi |
| **Movimento & Automações** | `/api/motion` | Detector de movimento zero-CPU nas 3 lentes com **Holofote Automático à Noite**, **Alarme Armado (Auto-Sirene)** e **Webhook HTTP** |
| **Gravação SD ON/OFF & Privacidade** | `libipc365_hook.so` (`live_hook`) | Pausa escrita no SD mantendo RTSP/Ao Vivo ativo + bloqueio total de conexões externas TCP/UDP da nuvem IPC365 (com *backoff* anti-CPU) |
| **Setup & Recuperação Wi-Fi 100% Offline** | `IPC365-CFW-Setup` / `/media/wifi.txt` | Se ficar 90s sem Wi-Fi abre hotspot automático (`http://192.168.233.1/`) **ou** aplica credenciais de `/media/wifi.txt` no SD |
| **MQTT Home Assistant Auto-Discovery** | Configurável na Web UI | Cria automaticamente 20+ entidades (Luz, Switches, Botões PTZ/Home/Ding-Dong, Sirene, Movimento, Sensores) no Home Assistant |
| **GitHub Auto-Update, OTA & Backup** | `/api/ota/check`, `/api/ota/github`, `/api/ota`, `/api/config/export` | Atualização automática via GitHub Releases em HTTPS nativo (mbedTLS estático, **totalmente desativável**), OTA manual e backup/restore de `config.json` |

---

## Segurança no Boot (Zero Risco de Brick)

O script de fábrica `/etc/init.d/run.sh` (somente leitura na flash) verifica automaticamente se existe `/media/debug.sh` no cartão SD:

1. Desativa *coredumps* no SD (`ulimit -c 0`), remove módulos de kernel NFS não utilizados e ativa governor adaptativo (`ondemand` se suportado).
2. Se existir `/media/wifi.txt` no cartão SD, aplica o novo SSID/senha em `/config/cfg.txt` (sincronizando `.bak` e `md5sum`) e renomeia para `wifi.txt.applied`.
3. Garante `adbd` ativo na porta `5555` (acesso de recuperação sempre disponível).
4. Copia `/media/cfw/ipc365d` e `/media/cfw/libipc365_hook.so` para `/tmp/` (RAM).
5. **Supervisor anti-OOM:** inicia `zrt_app` primeiro com 100% da RAM contígua livre e `oom_score_adj=-500`, e só sobe `/tmp/ipc365d` 8s depois com `oom_score_adj=500`. Se o `zrt_app` reiniciar, o supervisor pausa o `ipc365d`, limpa/desfragmenta a RAM e sobe tudo novamente sozinho (com fallback automático sem hook se encerrar em < 25s).
6. **Watchdog de Hotspot Offline:** se após 90s a câmera não obtiver IP no Wi-Fi, abre automaticamente o ponto de acesso de configuração **`IPC365-CFW-Setup`** (`http://192.168.233.1/`).

> **Para desfazer e voltar 100% ao firmware original de fábrica:** basta remover o cartão SD ou apagar o arquivo `/media/debug.sh`.

---

## Uso 100% Offline & Recuperação de Wi-Fi (Sem Internet e Sem App Original!)

Todo o firmware funciona **100% sem acesso à internet** (painel web, 3 câmeras ao vivo, áudio, interfone, gravações no SD, PTZ/presets, RTSP, ONVIF e MQTT).

Se você **trocar de roteador, mudar o nome (SSID) ou a senha do Wi-Fi** (ou levar a câmera para um local sem internet), existem **2 formas automáticas de reconfigurar o Wi-Fi sem precisar resetar a câmera nem usar o app chinês IPC365**:

### Modo 1 — Hotspot Automático de Emergência (sem tirar o cartão SD)
1. Ligue a câmera normalmente e aguarde **90 segundos**.
2. Como não haverá conexão com o roteador antigo, o `debug.sh` inicia automaticamente um hotspot Wi-Fi usando o `hostapd` + `udhcpd` nativos da câmera:
   * **Rede Wi-Fi:** `IPC365-CFW-Setup`
   * **Senha:** `12345678`
   * **Painel Web:** `http://192.168.233.1/`
3. Conecte seu celular ou computador nessa rede, abra `http://192.168.233.1/`, faça login e vá em **Segurança & Integrações → Imagem, Relógio & Wi-Fi**.
4. Informe o novo **SSID** e **Senha Wi-Fi**, clique em **Salvar Wi-Fi** e confirme para reiniciar. A câmera já volta conectada na nova rede!

> Quando o Wi-Fi normal está funcionando, o watchdog detecta o IP em segundos e encerra silenciosamente, sem interferir no uso normal.

### Modo 2 — Arquivo `wifi.txt` no Cartão SD
1. Coloque o cartão microSD em qualquer computador ou celular e crie um arquivo de texto chamado **`wifi.txt`** na **raiz do cartão** (`/media/wifi.txt`) com:
   ```ini
   SSID=NomeDoNovoWiFi
   PASS=SenhaDoNovoWiFi
   ```
2. Insira o cartão na câmera e ligue: no boot, o `debug.sh` grava as credenciais em `/config/cfg.txt` (mantendo backup em `/media/cfw/cfg.txt.stock` e sincronizando `.bak` + `md5sum`), renomeia o arquivo para `wifi.txt.applied` e já conecta direto na rede nova!

### Relógio sem Internet
* Se a câmera estiver sem acesso NTP (ex.: rede isolada ou **Bloqueio de Nuvem** ligado), basta abrir **Segurança & Integrações → Imagem, Relógio & Wi-Fi** e clicar em **🕐 Sincronizar Hora** para acertar o relógio interno direto pelo navegador.

---

## Instalação Rápida (Windows + Docker + ADB)

### Pré-requisitos
* Câmera conectada no Wi-Fi com ADB acessível na porta `5555` (ex.: `192.168.3.23:5555`) e cartão microSD inserido.
* **Docker Desktop** (para compilar binário ARMv7 `musl 1.1.24` idêntico ao da câmera) e **ADB** (`Minimal ADB and Fastboot` ou `platform-tools`).

### Passos
```powershell
# 1. Compilar o firmware ARMv7 (gera firmware\out\ipc365d e libipc365_hook.so)
.\firmware\build.ps1

# 2. Instalar na câmera + ativar boot automático no cartão SD (/media/debug.sh)
.\firmware\deploy.ps1 -Target 192.168.3.23:5555 -InstallBoot
```

Após instalar, acesse: **http://192.168.3.23/**
* **Login padrão inicial:** `admin` / `ipc365` (altere na aba **Segurança & Integrações**).
* Para ativar o modo **Hook Tempo Real** na primeira vez, clique em **Reiniciar Câmera** na aba *Gráficos & Logs* (leva ~25s).
* Atualizações futuras podem ser feitas direto pelo navegador em **Segurança & Integrações → Atualização OTA**.

---

## Guia Completo: Setup no Home Assistant (Sem PC e Sem HACS!)

Com o **IPC365-CFW**, você **não precisa** de HACS, nem de PC ligado, nem de Add-on ponte. Tudo funciona nativamente no Home Assistant usando **ONVIF + MQTT + Generic Camera / go2rtc**.

### Passo 1 — Ativar Controles e Sensores via MQTT Auto-Discovery
1. No Home Assistant, confirme que o broker **Mosquitto** e a integração **MQTT** estão ativos (*Configurações → Dispositivos e serviços → MQTT*).
2. Abra o painel da câmera em `http://192.168.3.23/` → aba **Segurança & Integrações** → card **Home Assistant (MQTT Auto-Discovery)**:
   * Ative o switch **Ativar MQTT Direto da Câmera**.
   * **IP do Broker:** IP do seu Home Assistant (ex.: `192.168.3.99`) | **Porta:** `1883`.
   * Preencha **Usuário** e **Senha** MQTT (os mesmos cadastrados no HA).
   * Clique em **Salvar & Reconectar MQTT**.
3. Em 3 segundos, o dispositivo **Câmera 3 Lentes IPC365** aparece automaticamente em **Configurações → Dispositivos e serviços → MQTT** com todas as entidades prontas:
   * `light.*_led_branco` (com dimmer 0–100%)
   * `switch.*_led_infravermelho_ir`, `switch.*_gravacao_cartao_sd`, `switch.*_modo_privacidade_bloquear_nuvem`, `switch.*_sirene_de_alarme`, `switch.*_alarme_armado_auto_sirene`, `switch.*_holofote_automatico_movimento`, `switch.*_ptz_modo_patrulha`
   * `binary_sensor.*_movimento`
   * `select.*_modo_noturno`, `select.*_filtro_ir_cut`
   * `button.*_ptz_esquerda / direita / cima / baixo / parar / posicao_home`, `button.*_campainha_ding_dong`, `button.*_reiniciar_camera`
   * `sensor.*_luminosidade_ldr`, `temperatura_soc`, `cartao_sd_usado`, `ram_livre`, `fps_lente_1/2/3`

### Passo 2 — Adicionar as 3 Câmeras de Vídeo no Home Assistant

Escolha **um** dos 2 jeitos abaixo (ambos 100% nativos no HA):

#### Jeito A — Integração ONVIF Nativa (Mais rápido — puxa as 3 lentes + PTZ automaticamente!)
1. No Home Assistant, vá em **Configurações → Dispositivos e serviços → + Adicionar integração → ONVIF**.
2. A câmera já aparece automaticamente por **WS-Discovery** (ou informe manualmente `Host: 192.168.3.23`, `Porta: 80`, e usuário/senha RTSP se você ativou senha).
3. O Home Assistant cria automaticamente as 3 câmeras (`Profile_cam0`, `Profile_cam1`, `Profile_cam2`) + serviço `onvif.ptz`!

#### Jeito B — Integração Generic Camera ou go2rtc (WebRTC sub-segundo)
* **Via Generic Camera** (*Configurações → Dispositivos e serviços → + Adicionar integração → Generic Camera*), adicione uma vez para cada lente:
  * **Stream Source URL:**
    * Lente 1 (PTZ): `rtsp://192.168.3.23:554/cam0`
    * Lente 2: `rtsp://192.168.3.23:554/cam1`
    * Lente 3: `rtsp://192.168.3.23:554/cam2`
  * **RTSP Transport Protocol:** `TCP`
  * *(Se ativou senha no RTSP, use `rtsp://usuario:senha@192.168.3.23:554/cam0`.)*
* **Via `go2rtc` (WebRTC instantâneo no Dashboard):**
  ```yaml
  streams:
    garagem_ptz: rtsp://192.168.3.23:554/cam0
    garagem_lente2: rtsp://192.168.3.23:554/cam1
    garagem_lente3: rtsp://192.168.3.23:554/cam2
  ```

### Passo 3 — Card Completo (3 Lentes Ao Vivo + PTZ 1-Clique + LED/IR/Sirene)
Cole em um cartão **Manual** no seu Dashboard do Home Assistant (ajustando os nomes das entidades se necessário):

```yaml
type: vertical-stack
cards:
  - type: picture-glance
    title: Garagem — Principal (PTZ)
    camera_image: camera.garagem_ptz
    camera_view: live
    fit_mode: cover
    entities:
      - entity: button.camera_3_lentes_ipc365_ptz_esquerda
        icon: mdi:arrow-left-bold
        tap_action:
          action: perform-action
          perform_action: button.press
          target:
            entity_id: button.camera_3_lentes_ipc365_ptz_esquerda
      - entity: button.camera_3_lentes_ipc365_ptz_cima
        icon: mdi:arrow-up-bold
        tap_action:
          action: perform-action
          perform_action: button.press
          target:
            entity_id: button.camera_3_lentes_ipc365_ptz_cima
      - entity: button.camera_3_lentes_ipc365_ptz_baixo
        icon: mdi:arrow-down-bold
        tap_action:
          action: perform-action
          perform_action: button.press
          target:
            entity_id: button.camera_3_lentes_ipc365_ptz_baixo
      - entity: button.camera_3_lentes_ipc365_ptz_direita
        icon: mdi:arrow-right-bold
        tap_action:
          action: perform-action
          perform_action: button.press
          target:
            entity_id: button.camera_3_lentes_ipc365_ptz_direita
      - entity: light.camera_3_lentes_ipc365_led_branco
      - entity: switch.camera_3_lentes_ipc365_led_infravermelho_ir
      - entity: switch.camera_3_lentes_ipc365_sirene_de_alarme
  - type: horizontal-stack
    cards:
      - type: picture-entity
        entity: camera.garagem_lente2
        name: Lente 2
        camera_view: live
        show_state: false
        fit_mode: cover
      - type: picture-entity
        entity: camera.garagem_lente3
        name: Lente 3
        camera_view: live
        show_state: false
        fit_mode: cover
```

---

## Referência Rápida da API REST & ONVIF

> Autenticação (quando Login Web está ativo): envie `X-API-Key: <TOKEN>` (ou `?token=<TOKEN>`, ou Cookie de sessão, ou `HTTP Basic Auth`).

* `GET /api/status` — Telemetria completa + estado de hardware, CPU real (`cpu_pct`), movimento, sirene, PTZ, imagem, Wi-Fi e FPS das 3 lentes
* `GET /api/history` — Últimas 120 amostras (temperatura, FPS, bitrate, CPU %, RAM, Load, LDR)
* `POST /api/ptz` — `{"dir":"left|right|up|down|stop","steps":100,"speed":4,"hold":0}`
* `GET /api/ptz/position` — Posição atual exata lida do contador do chip TMI8150B (`pan`, `tilt`, `moving`, `calibrated`)
* `GET /api/ptz/presets` · `POST /api/ptz/preset/save` (`{"name":"Portao"}` ou `slot`/`pan`/`tilt`) · `POST|GET /api/ptz/preset/goto` (`{"name":"Portao"}` ou `slot`/`speed`) · `POST /api/ptz/preset/delete`
* `POST /api/ptz/goto` (`{"pan":400,"tilt":-120,"speed":5}`) · `POST /api/ptz/calibrate` (calibração física nos batentes) · `POST /api/ptz/home` · `POST /api/ptz/patrol`
* `POST /api/led` (`{"brightness":0..100}`) · `POST /api/ir` (`{"on":true}`) · `POST /api/ircut` (`{"mode":"day|night"}`) · `POST /api/night_mode`
* `POST /api/siren` (`{"on":true,"duration":15}`) · `POST /api/audio/volume` (`{"volume":0..100}`) · `POST /api/audio/play` (`{"sound":"dingdong|motion|smoke|call"}`) · `POST /api/audio/wav` (body WAV PCM)
* `POST /api/image_cfg` (`{"flip_180":false,"power_freq":60,"wdr_backlight":false,"mic_volume":35,"restart_video":true}`) · `POST /api/zrt_lean` (`{"enabled":true,"restart_video":true}`)
* `POST /api/time` (`{"epoch":1797500000}`) · `POST /api/wifi` (`{"ssid":"...","key":"...","reboot":true}`)
* `POST /api/motion` (`{"motion_enabled":true,"motion_sensitivity":55,"motion_floodlight":true,"motion_siren":false,"motion_webhook":"http://..."}`)
* `POST /api/recording` (`{"enabled":true|false}`) · `POST /api/privacy` (`{"block_cloud":true|false}`) · `POST /api/recordings/purge` (`{"mode":"keep_today|all"}`)
* `GET /api/play?path=YYYY-MM-DD/arquivo.264&ch=0&pos=0&dl=0` — Stream ou download `.mp4` de gravação
* `GET /stream/cam0..2.mp4` · `/stream/audio.alaw` · `/stream/cam0..2.ts` · `/stream/cam0..2.h264` · `/snapshot/cam0..2.h264`
* `POST /api/ota/check` · `POST /api/ota/github` · `POST /api/ota/settings` · `POST /api/ota` (binário ELF `ipc365d`) · `GET /api/config/export` · `POST /api/config/import` · `POST /api/optimize`
* `POST /onvif/device_service` · `/onvif/media_service` · `/onvif/ptz_service` (ONVIF Profile S + PTZ + 12 Presets)
