# Guia Completo de Setup — IPC365 3 Lentes no Home Assistant

Este guia mostra passo a passo como colocar **1 ou várias câmeras IPC365 / Allwinner V851SE (3 lentes)** funcionando 100% localmente no Home Assistant — com **as 3 imagens ao vivo**, **PTZ + Presets**, **Sirene/Alto-falante**, **LED Branco dimmer**, **Infravermelho**, **Filtro IR-Cut**, **detecção de movimento** e **sensores**.

> ⭐ **Qual opção escolher?**
> * **Opção 1 (⭐ Recomendada): Custom Firmware Nativo (`IPC365-CFW`)** — roda direto dentro da câmera (`http://<IP>/` + `rtsp://<IP>:554/cam0..2` + **ONVIF** + **MQTT**). **Não precisa de PC ligado, nem Add-on, nem HACS!**
> * **Opção 2 (Alternativa): Ponte Externa (`ipc365_bridge`)** — roda no Home Assistant (Add-on + Integração via Marketplace) ou em PC/Docker sem usar `/media/debug.sh` no SD.

---

# ⭐ Opção 1 — Setup com Custom Firmware Nativo (`IPC365-CFW`) *(Recomendado)*

## 1.1. Instalar o Firmware na Câmera (1 minuto, Zero Risco de Brick)
No Windows (com Docker Desktop e ADB instalados):
```powershell
.\firmware\build.ps1
.\firmware\deploy.ps1 -Target 192.168.3.23:5555 -InstallBoot
```
* Abra **`http://192.168.3.23/`** (login padrão inicial: `admin` / `ipc365` — troque na aba **Segurança & Integrações**).
* Na primeira instalação, clique em **Reiniciar Câmera** na aba *Gráficos & Logs* para ativar o **Hook Tempo Real** (`live_hook`) no boot.
* *(Para voltar 100% ao firmware de fábrica um dia, basta remover o cartão SD ou apagar `/media/debug.sh`.)*

## 1.2. Conectar Controles, Sirene, Movimento e Sensores via MQTT (Automático)
1. Garanta que o **Mosquitto Broker** e a integração **MQTT** estejam ativos no Home Assistant.
2. Em `http://192.168.3.23/` → aba **Segurança & Integrações** → **Home Assistant (MQTT Auto-Discovery)**:
   * Ative **Ativar MQTT Direto da Câmera**.
   * Informe o **IP do Home Assistant** (ex.: `192.168.3.99`), porta `1883`, **Usuário** e **Senha MQTT**.
   * Clique em **Salvar & Reconectar MQTT**.
3. Todas as entidades (PTZ, Home, Patrulha, LED Branco dimmer, IR, IR-Cut, Modo Noturno, Sirene, Campainha Ding-Dong, Alarme Armado, Holofote Automático, Movimento, Gravação SD ON/OFF, Bloqueio de Nuvem, LDR, Temperatura, RAM, SD %, FPS) aparecem automaticamente em **Configurações → Dispositivos e serviços → MQTT**.

## 1.3. Adicionar as 3 Câmeras de Vídeo (ONVIF Nativo ou Generic Camera / go2rtc)
* **Jeito A — ONVIF Nativo (puxa as 3 lentes + PTZ automaticamente):**
  1. **Configurações → Dispositivos e serviços → + Adicionar integração → ONVIF**.
  2. A câmera aparece via **WS-Discovery** (ou digite `Host: 192.168.3.23`, `Porta: 80`).
  3. O HA cria automaticamente as 3 câmeras (`Profile_cam0`, `Profile_cam1`, `Profile_cam2`) e o controle `onvif.ptz`.
* **Jeito B — Generic Camera ou `go2rtc` (WebRTC instantâneo):**
  * URLs RTSP (transporte **TCP**):
    * `rtsp://192.168.3.23:554/cam0` (Lente 1 — Principal / PTZ)
    * `rtsp://192.168.3.23:554/cam1` (Lente 2)
    * `rtsp://192.168.3.23:554/cam2` (Lente 3)
  * *(Se você ativou senha RTSP na aba Segurança, use `rtsp://usuario:senha@192.168.3.23:554/cam0`.)*

> Veja também o guia técnico completo do firmware + cartão Lovelace pronto em [firmware/README.md](../firmware/README.md).

---

# Opção 2 — Setup com Ponte Externa (`ipc365_bridge` — Add-on + Integração Marketplace)

## 1. Entendendo as Peças (Add-on vs Integração no Marketplace)

Muita gente fica em dúvida se precisa manter os dois instalados. **Sim — se você usar a Opção 2 (Ponte Externa), eles fazem papéis diferentes e trabalham juntos:**

| Componente | Onde fica no HA | O que faz | Obrigatório? |
| :--- | :--- | :--- | :---: |
| **Aplicativo (Add-on)**<br>`IPC365 3-Lens Camera Bridge` | *Configurações → Aplicativos (Add-ons)* | Conecta na câmera via Wi-Fi (ADB `:5555` + TCP `:9000`), extrai os 3 vídeos 1080p do cartão SD, envia comandos de hardware (PTZ/LED/IR) e serve o painel web na porta `8088` (`8089`, `8090` para câmeras extras). | **Sim** *(na Opção 2, a menos que rode o bridge em um PC/Docker separado)* |
| **Integração Nativa (Marketplace)**<br>`IPC365 3-Lens Camera Bridge` | *Marketplace / Integrações* e *Configurações → Dispositivos e Serviços* | Conecta no Add-on (`http://127.0.0.1:8088`) e cria automaticamente **1 dispositivo com 31 entidades** no Home Assistant — incluindo as **3 câmeras ao vivo** + todos os controles e sensores. | **Recomendado** *(na Opção 2)* |
| **MQTT Auto-Discovery** *(opcional)* | *Dispositivos e Serviços → MQTT* | Alternativa leve. Cria os **28 controles e sensores** (sem entidades de vídeo ao vivo). | **Opcional** *(desative se usar a Integração Nativa para não duplicar)* |

```mermaid
flowchart LR
    CAM["Câmera IPC365 (Wi-Fi)\nADB :5555 + TCP :9000"] <--> ADDON["1) Add-on / Aplicativo\nBridge rodando no HA\n(:8088, :8089, ...)"]
    ADDON <--> INT["2) Integração Nativa (HACS)\nCria 31 entidades automáticas\n(3 Câmeras ao Vivo + PTZ + Sensores)"]
    INT --> DASH["Dashboard / App do Home Assistant"]
```

---

## 2. Pré-requisitos (Antes de Começar)

1. **Cartão microSD inserido e gravando na câmera:** o bridge lê o vídeo ao vivo a partir do arquivo `.264` gravado continuamente em `/media/`. Sem microSD gravando, os controles funcionam, mas o vídeo fica em `0 fps`.
2. **IP fixo (Reserva DHCP) no roteador:** configure uma reserva DHCP no seu roteador para o MAC de cada câmera (ex.: `192.168.1.50`, `192.168.1.51`). Assim o IP nunca muda se faltar energia.
3. **ADB acessível na porta `5555`:** a câmera precisa estar na mesma rede local do Home Assistant com a porta `5555` alcançável.
4. **HACS instalado** *(recomendado para instalar a Integração Nativa em 1 clique — caso não tenha HACS, também há o método manual abaixo)*.

---

## 3. Passo 1 — Instalar e Configurar o Add-on (Aplicativo)

### 3.1. Adicionar o repositório na Loja de Aplicativos
1. No Home Assistant, vá em **Configurações → Aplicativos (Add-ons) → Loja de Aplicativos**.
2. Clique nos **3 pontinhos (`⋮`)** no canto superior direito → **Repositórios**.
3. Cole a URL abaixo e clique em **Adicionar**:
   ```text
   https://github.com/pedruhb/ipc365-v851se-ha-bridge
   ```
4. Feche a janela, atualize a página (`F5`), procure por **IPC365 3-Lens Camera Bridge** e clique em **Instalar**.

### 3.2. Configurar 1 ou mais câmeras
1. Abra a aba **Configuração** do Add-on.
2. Em **`cameras`**, cadastre sua(s) câmera(s). Só é obrigatório preencher **`name`** e **`target`** (IP:5555):

   **Exemplo para 1 câmera:**
   ```yaml
   cameras:
     - name: "Câmera Frente"
       target: "192.168.1.50:5555"
   ```

   **Exemplo para 2 ou mais câmeras:**
   ```yaml
   cameras:
     - name: "Câmera Frente"
       target: "192.168.1.50:5555"
     - name: "Câmera Quintal"
       target: "192.168.1.51:5555"
   ```
   > **Campos opcionais em cada câmera:** `http_port` (se omitido, usa automaticamente `8088`, `8089`, `8090`...), `tcp_port` (padrão `9000`) e `mqtt_base_topic` (gerado automaticamente por câmera).
   > **Nota:** cada câmera ganha automaticamente uma porta ADB isolada (`5037`, `5038`, `5039`...) e pasta de dados própria — se uma câmera cair do Wi-Fi, não afeta as outras.

3. **Sobre o MQTT (`mqtt_auto`):**
   - Se você vai usar a **Integração Nativa (Passo 2 abaixo)**, desative **`mqtt_auto: false`** para evitar dispositivos duplicados.
   - Deixe `mqtt_auto: true` apenas se não for usar a Integração Nativa.
4. Clique em **Salvar**.

### 3.3. Iniciar e conferir o log
1. Volte na aba **Informações** do Add-on:
   - Ative **Iniciar na inicialização** e **Watchdog**.
   - *(Opcional)* Ative **Mostrar na barra lateral** para ter o painel web das 3 lentes + áudio + PTZ direto no menu lateral.
2. Clique em **Iniciar**.
3. Abra a aba **Registro (Logs)** e confirme a tabela inicial com a URL de cada câmera:
   ```text
   [ADDON] #1 'Câmera Frente'  | alvo=192.168.1.50:5555 | URL Integracao=http://127.0.0.1:8088 | ADB=:5037
   [ADDON] #2 'Câmera Quintal' | alvo=192.168.1.51:5555 | URL Integracao=http://127.0.0.1:8089 | ADB=:5038
   ```
4. Clique em **Abrir interface web** para validar que as 3 lentes estão abrindo ao vivo.

---

## 4. Passo 2 — Instalar a Integração Nativa (Cria as 3 Câmeras ao Vivo!)

### Opção A — Via HACS (Recomendado)
1. No menu lateral do Home Assistant, abra **HACS**.
2. Clique nos **3 pontinhos (`⋮`)** no canto superior direito → **Repositórios personalizados**.
3. Preencha:
   - **Repositório:** `https://github.com/pedruhb/ipc365-v851se-ha-bridge`
   - **Tipo:** `Integração`
4. Clique em **Adicionar**.
5. Pesquise por **IPC365 3-Lens Camera Bridge** dentro do HACS, abra e clique em **Baixar**.
6. **Reinicie o Home Assistant** (*Configurações → Sistema → Reiniciar*). Este passo é obrigatório!

### Opção B — Instalação Manual (Sem HACS)
1. Baixe este repositório e copie a pasta `custom_components/ipc365_bridge` inteira para:
   ```text
   /config/custom_components/ipc365_bridge/
   ```
   *(Confirme que todos os arquivos `.py` — especialmente `__init__.py`, `camera.py`, `api.py`, `coordinator.py`, `config_flow.py`, `light.py`, `switch.py`, `select.py`, `number.py`, `button.py`, `sensor.py`, `binary_sensor.py` — e `manifest.json` estão lá dentro.)*
2. **Reinicie o Home Assistant**.

---

## 5. Passo 3 — Adicionar as Câmeras no Home Assistant

1. Vá em **Configurações → Dispositivos e Serviços → + Adicionar Integração**.
2. Pesquise por **IPC365 3-Lens Camera Bridge** e clique nela.
3. Preencha o formulário para a **1ª câmera**:
   - **URL do Bridge:** `http://127.0.0.1:8088`
   - **Token de API:** *(deixe em branco quando o Add-on roda no próprio HA)*
   - **Nome do Dispositivo:** ex. `Câmera Frente`
4. Clique em **Enviar**.
5. **Para adicionar a 2ª câmera (ou mais):** clique novamente em **+ Adicionar Integração → IPC365 3-Lens Camera Bridge** e informe:
   - **URL do Bridge:** `http://127.0.0.1:8089` *(use a porta exibida no log do Add-on: `8089`, `8090`, ...)*
   - **Token de API:** *(em branco)*
   - **Nome do Dispositivo:** ex. `Câmera Quintal`

### O que é criado automaticamente em cada dispositivo (31 entidades)
Ao clicar no dispositivo em *Configurações → Dispositivos e Serviços → IPC365 3-Lens Camera Bridge*, você verá tudo junto:
- **3 Câmeras ao Vivo:** `Lente Principal (PTZ)`, `Lente 2` e `Lente 3` (stream H.264/MPEG-TS com WebRTC/HLS nativo do HA + snapshots JPEG)
- **Iluminação e Visão Noturna:** `LED Branco` (dimmer 0–100%), `LED Infravermelho (IR)`, `Filtro IR-Cut` (`Dia (Colorido)` / `Noite (IR)`)
- **Motor PTZ:** botões `Cima`, `Baixo`, `Esquerda`, `Direita`, `Parar` + sliders `PTZ Passos` e `PTZ Velocidade`
- **Movimento e Ambiente:** `Movimento / Alarme (zrt_app)`, `Último Evento Movimento`, `Luminosidade LDR`, `Ambiente Escuro (LDR)`
- **Diagnóstico e Manutenção:** `Câmera Conectada (ADB)`, `Stream de Vídeo Ativo`, `Temperatura SoC`, `RAM Disponível`, `Uso de RAM`, `CPU Load (1m)`, `Cartão SD Usado`, `FPS Câmera 0/1/2`, `Transporte de Vídeo`, `Uptime Câmera`, botões `Reiniciar zrt_app` e `Reconectar ADB`.

---

## 6. Passo 4 — Colocar as 3 Imagens + Controles no Dashboard

### Jeito mais rápido (pela interface visual)
1. Abra seu painel (**Visão Geral**) → clique no ícone de **lápis (Editar painel)** no canto superior direito → **+ Adicionar cartão**.
2. Escolha **Entidade de imagem (Picture Entity)**.
3. Selecione a câmera (ex.: `camera.camera_frente_lente_principal_ptz`).
4. Em **Visualização da câmera**, mude para **Ao vivo (`live`)** e clique em **Salvar**.
5. Repita para a `lente_2` e `lente_3`.

### Card completo pronto (3 lentes ao vivo + botões PTZ + LED/IR/Sensores)
No modo **Adicionar cartão → Manual (YAML)**, cole o bloco abaixo ajustando o prefixo `camera_frente` para o nome do seu dispositivo:

```yaml
type: vertical-stack
cards:
  - type: picture-entity
    entity: camera.camera_frente_lente_principal_ptz
    camera_view: live
    name: "Lente Principal (PTZ)"
  - type: horizontal-stack
    cards:
      - type: picture-entity
        entity: camera.camera_frente_lente_2
        camera_view: live
        name: "Lente 2"
      - type: picture-entity
        entity: camera.camera_frente_lente_3
        camera_view: live
        name: "Lente 3"
  - type: grid
    columns: 3
    square: false
    cards:
      - type: button
        name: "Esquerda"
        icon: mdi:arrow-left-bold
        tap_action:
          action: perform-action
          perform_action: button.press
          target:
            entity_id: button.camera_frente_ptz_esquerda
      - type: button
        name: "Cima"
        icon: mdi:arrow-up-bold
        tap_action:
          action: perform-action
          perform_action: button.press
          target:
            entity_id: button.camera_frente_ptz_cima
      - type: button
        name: "Direita"
        icon: mdi:arrow-right-bold
        tap_action:
          action: perform-action
          perform_action: button.press
          target:
            entity_id: button.camera_frente_ptz_direita
      - type: button
        name: "Parar"
        icon: mdi:stop-circle
        tap_action:
          action: perform-action
          perform_action: button.press
          target:
            entity_id: button.camera_frente_ptz_parar
      - type: button
        name: "Baixo"
        icon: mdi:arrow-down-bold
        tap_action:
          action: perform-action
          perform_action: button.press
          target:
            entity_id: button.camera_frente_ptz_baixo
      - type: button
        name: "IR"
        icon: mdi:led-on
        tap_action:
          action: toggle
          entity: switch.camera_frente_led_infravermelho_ir
  - type: entities
    entities:
      - entity: light.camera_frente_led_branco
      - entity: select.camera_frente_filtro_ir_cut
      - entity: binary_sensor.camera_frente_movimento_alarme_zrt_app
      - entity: sensor.camera_frente_luminosidade_ldr
      - entity: sensor.camera_frente_temperatura_soc
```

---

## 7. Alternativa: Rodando o Bridge em um PC / Docker Externo

Se o Home Assistant **não** tiver Add-ons (ex.: Home Assistant Container) ou você preferir rodar o bridge no Windows/Linux:
1. Rode o bridge no PC (`start.bat <IP_DA_CAMERA>` no Windows ou `./start.sh <IP_DA_CAMERA>` no Linux).
2. Abra `http://localhost:8088/` no PC e copie o **Token de API** (no card *Home Assistant, MQTT & Segurança* ou no arquivo `bridge_config.json`).
3. No Home Assistant, instale a **Integração Nativa** (Passo 2) e ao adicionar a integração informe:
   - **URL do Bridge:** `http://<IP_DO_PC>:8088`
   - **Token de API:** `<COLE_SEU_TOKEN_AQUI>`

---

## 8. Limpeza e Atualizações

### Removendo o dispositivo antigo do MQTT (se você usava antes)
1. Na aba **Configuração** do Add-on, desative **`mqtt_auto: false`**, salve e reinicie o Add-on.
2. Vá em **Configurações → Dispositivos e Serviços → MQTT** → clique no dispositivo antigo (**28 entidades**) → **⋮ → Excluir**.

### Como atualizar no futuro
- **Add-on (Aplicativo):** sempre que a versão em `ipc365_bridge/config.yaml` subir, o Home Assistant mostra o botão **Atualizar** na aba *Aplicativos*.
- **Integração Nativa:** o **HACS** avisa quando houver atualização (ou clique em **⋮ → Baixar novamente** no HACS e reinicie o Home Assistant).

---

## 9. Solução de Problemas Comuns

| Problema | Causa provável | Como resolver |
| :--- | :--- | :--- |
| **`ModuleNotFoundError: No module named 'custom_components.ipc365_bridge.camera'`** | Download incompleto no HACS, remoção acidental da integração no HACS ou falta de reinício após baixar. | No HACS, abra **IPC365 3-Lens Camera Bridge → ⋮ → Baixar novamente** e **reinicie o Home Assistant**. |
| **Câmera aparece dentro do MQTT com 28 entidades e sem imagem** | Esse é o dispositivo do MQTT Auto-Discovery, não a Integração Nativa. | Instale a integração pelo **HACS** (Passo 2) e adicione em **Dispositivos e Serviços → + Adicionar Integração** (Passo 3). |
| **Imagem preta ou `0 fps`** | Sem cartão microSD gravando na câmera ou ADB desconectado. | Confirme que há microSD inserido com gravação contínua e cheque `Câmera Conectada (ADB)` + o log do Add-on. |
| **Erro "Não foi possível conectar ao bridge"** | Add-on parado, porta errada ou token incorreto. | Confirme que o Add-on está **Em execução** e verifique a porta exata (`8088`, `8089`...) nos logs do Add-on. |
| **Erro "Token de API inválido"** | Acesso vindo de fora de `127.0.0.1` sem o token correto. | Copie o `api_token` em `bridge_config.json` (ou painel web `http://localhost:8088/`) e cole na integração. |
| **IP trocado na interface web voltou ao antigo após reiniciar** | A lista `cameras` na aba **Configuração do Add-on** tem prioridade sobre o campo da interface web. | Salve o IP definitivo na aba **Configuração** do Add-on e fixe o IP da câmera no roteador (reserva DHCP). |
| **FPS mais baixo à noite (~5–6 fps)** | Comportamento do firmware original da câmera (`limit_fps 5` no modo noturno). | Normal no escuro; de dia volta a ~12–15 fps por lente. |
