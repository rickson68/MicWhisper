# MicWhisper

Este projeto foi criado como prova de conceito para um aparato de transcrição de fala em tempo real. Desenvolvido como projeto final da disciplina de **Software em Tempo Real**.

## Funcionamento

O som é captado através do módulo MAX4466 e seu sinal enviado pelo pino GPIO 34. No ESP32 essa captura acontece periodicamente de acordo com taxa de amostragem do áudio (16 kHz) e chunks PCM de 100 ms são produzidos e enviados através da rede usando o protocolo WebSocket para um túnel efêmero da Cloudflare que permite a comunicação entre o ESP32 e um ambiente interno no Google Colab. Os chunks de áudio são concatenados e processados pelo modelo **Whisper**. Simultaneamente um outro cliente (Monitor) está conectado pelo mesmo túnel, entretanto com a função de receber pelo WebSocket chunks de transcrição para montar o texto dito em uma tela.

```mermaid
flowchart LR
A["🎤 MAX4466"] --> B["📡 ESP32"]
B ==>|"/ws<br/>100ms chunks"| C["☁️ Túnel Cloudflare"]
C --> D["☁️ Colab"]
D ==> E["🧠 Faster Whisper"]
D ==>|"transcrição"| C
C ==>|"WebSocket<br/>/ws/get"| F["🖥️ Tela de Transcrição"]

    classDef box fill:#1e293b,stroke:#38bdf8,stroke-width:2px,color:#f8fafc,rx:8,ry:8
    classDef ai fill:#1e293b,stroke:#4ade80,stroke-width:2px,color:#f8fafc,rx:8,ry:8
    class A,B,C,D,F box
    class E ai
```

### Dispositivo Microfone

O projeto foi conceitualizado pensando no tempo como um requisito não flexível. Idealmente, um sistema de transcrição de fala em tempo real deve trabalhar em tarefas como captura de fala e transmissão sem perder nenhum deadline. A captura e envio não podem atrasar e idealmente aspectos externos a esse contexto como por exemplo, o meio de transmissão, devem colaborar para um funcionamento adequado do sistema.
Para isso, o código empregado no ESP32 faz o uso do sistema **FreeRTOS** e emprega 2 tarefas, uma interrupção de timer e duas filas. Não há mutex nem semáforo explícito: a sincronização é feita por uma task notification e pelas filas.

Valores usados com PACKET_MS = 100: 1600 amostras e 3200 bytes por packet, 10 packets/s. Formato do packet: PCM de 16 bits com sinal, little-endian, mono, 16 kHz, sem cabeçalho.

```mermaid
flowchart LR
T["Timer de hardware<br/>16 kHz"] -->|"ISR: notifica"| S["taskSampler<br/>core 1, prioridade máxima"]
S -->|"índice do packet pronto"| R[("readyQ")]
R --> N["taskNetwork<br/>core 0, prioridade 5"]
N -->|"sendBIN: 3200 B"| W["WebSocket (wss)"]
N -->|"devolve o índice"| F[("freeQ")]
F --> S
```

### Tarefas

| Elemento              | Núcleo                  | Prioridade                          | Função                                                           |
| --------------------- | ----------------------- | ----------------------------------- | ---------------------------------------------------------------- |
| `onSampleTimer` (ISR) | —                       | interrupção                         | Dispara a 16 kHz e só acorda a `taskSampler`. Não lê o ADC.      |
| `taskSampler`         | 1                       | máxima (`configMAX_PRIORITIES - 1`) | Espera o tick, lê o ADC (`adc1_get_raw`) e chama `pushSample`.   |
| `taskNetwork`         | 0 (junto da pilha WiFi) | 5                                   | Roda `ws.loop()`, envia os packets prontos e imprime o `[STAT]`. |
| `loop()`              | —                       | —                                   | Apaga a si mesma (`vTaskDelete`). Tudo roda nas tarefas.         |

A amostragem fica sozinha no core 1, para a pilha WiFi (core 0) não competir com ela.

#### Requisitos temporais

| Requisito                                    | Como é atendido                                                                                                                 | Como é medido           |
| -------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------- | ----------------------- |
| Amostrar a 16 kHz (período de 62,5 µs)       | Timer de hardware: 2 MHz ÷ 125 ticks. O período vem do hardware, não de `vTaskDelay`, então o erro não se acumula (sem deriva). | `taxa_real` no `[STAT]` |
| Não perder ticks se a tarefa atrasar         | A notificação é um **contador**: ticks acumulam. Se `pending > 1`, houve atraso.                                                | `atrasos`               |
| Ler o ADC rápido o bastante                  | `adc1_get_raw` (leitura nativa). O `analogRead` é lento demais e derrubava a taxa para ~8 kHz.                                  | `taxa_real`             |
| Montar packets de `PACKET_MS` sem `malloc`   | Pool fixo `packets[PACKET_POOL][SAMPLES_PER_PACKET]`, alocado em tempo de compilação.                                           | —                       |
| Absorver oscilação da rede                   | O pool dá folga de `PACKET_POOL × PACKET_MS` (ex.: 16 × 100 ms = 1,6 s; confira o seu `PACKET_POOL`).                           | `drop_pool`             |
| Nunca atrasar a amostragem por causa da rede | O sampler só usa as filas **sem esperar** (timeout 0). Sem packet livre, descarta o packet inteiro.                             | `drop_pool`             |
| Rodar em número de ciclos previsível         | O filtro de DC usa só aritmética inteira (ponto fixo).                                                                          | —                       |

### Sincronização

- Semáforo (task notification): a ISR chama `vTaskNotifyGiveFromISR` e a `taskSampler` bloqueia em `ulTaskNotifyTake(pdFALSE, portMAX_DELAY)`. É um semáforo contador leve. A tarefa dorme até o tick, sem polling.
- Filas `freeQ` e `readyQ`: guardam **índices** de packets, não os dados. O áudio fica em `packets[][]`, e só o índice (4 bytes) é copiado pela fila. Ao `setup`, a `freeQ` recebe todos os índices.
- Propriedade do packet: em qualquer instante, um packet pertence a uma só tarefa (livre, em preenchimento no sampler ou em envio na rede). Como a posse só muda pelas filas, **não há dado compartilhado a proteger**. Por isso não há mutex, e também não há risco de inversão de prioridade entre o sampler (prioridade máxima) e a rede.
- Invariante: circulam exatamente `PACKET_POOL` índices e cada fila tem essa capacidade, então nenhuma fila transborda.
- Corrida conhecida (benigna): os contadores de estatística são `volatile`, que não é atômico. A maioria tem um único escritor. Só `statRawMin`/`statRawMax` são atualizados pelo sampler e zerados pela rede. Isso afeta apenas o diagnóstico, nunca o áudio.

### Fluxo de um packet

1. Na inicialização, todos os índices estão na `freeQ`.
2. O sampler pega um índice da `freeQ` (sem esperar) e preenche amostra por amostra.
3. Com `SAMPLES_PER_PACKET` amostras, envia o índice para a `readyQ`.
4. A `taskNetwork` espera até 2 ms por um índice. Se conectada, envia com `ws.sendBIN`.
5. Devolve o índice à `freeQ`.

O timeout curto de 2 ms garante que `ws.loop()` (ping, pong, reconexão) continue rodando mesmo sem packets.

### Tratamento do sinal

O MAX4466 entrega o sinal com um nível de DC de cerca de VCC/2. Cada amostra de 12 bits passa por um filtro passa-alta de um polo em ponto fixo (`dc += (x - dc) >> 10`, frequência de corte de ~2,5 Hz) e é convertida para 16 bits com sinal. O ADC usa 12 bits e atenuação de 11 dB (faixa de 0 a ~3,3 V), no **GPIO34**, que pertence ao ADC1 (o ADC2 não pode ser usado junto com o WiFi).

### Rede

WiFi em modo estação, sem economia de energia (`WiFi.setSleep(false)`) para reduzir a oscilação de latência, com reconexão automática. O WebSocket reconecta a cada 2 s e usa heartbeat (ping a cada 15 s, timeout de 3 s, 2 falhas toleradas).

### Monitoramento: linha `[STAT]` (a cada 5 s)

| Campo         | Significado                                                | Valor saudável                                           |
| ------------- | ---------------------------------------------------------- | -------------------------------------------------------- |
| `taxa_real`   | Amostras por segundo realmente geradas                     | ~16000 Hz                                                |
| `pkt/s`       | Packets enviados por segundo                               | 10 (com 100 ms)                                          |
| `adc min/max` | Faixa bruta do ADC na janela de 5 s                        | Variação clara ao falar; evite chegar perto de 0 ou 4095 |
| `atrasos`     | Ticks do timer atendidos com atraso (deadlines perdidos)   | 0                                                        |
| `drop_pool`   | Packets descartados por falta de buffer                    | 0                                                        |
| `drop_rede`   | Packets descartados por falta de conexão ou falha de envio | 0                                                        |
| `rssi`        | Intensidade do sinal WiFi                                  | acima de ~-70 dBm                                        |

### Classificação e limites

- **Amostragem:** quase _hard real-time_, guiada pelo timer de hardware. Perda de prazo é detectada e contada.
- **Transmissão:** _soft real-time_. WiFi e TCP não são determinísticos, então o sistema usa um pool com folga e descarte controlado em vez de garantir entrega.
- Um packet perdido vira um pequeno corte no áudio, mas nunca atrasa a captura seguinte.

## Estrutura de arquivos

| Arquivos                       | Função                                                                                          |
| ------------------------------ | ----------------------------------------------------------------------------------------------- |
| client.py                      | Apenas um cliente para enviar pacotes usando streams de áudio do computador. Usado para testes. |
| monitor.py                     | Script usado para receber os pacotes do Colab via WebSocket e montar eles em um painel.         |
| servidor_websocket_colab.ipynb | Este é o notebook que deve rodar do lado do Google Colab para processar a fala.                 |
| esp32-mic/                     | Este diretório contém o código para o dispositivo ESP32 + módulo MAX4466. Feito com o FreeRTOS. |

## Como fazer funcionar.

### Google Colab (Servidor):

- Carregue o servidor_websocket_colab.ipynb no Google Colab em um ambiente de processamento com GPU e Python. Neste projeto nós usamos a GPU L4.
- Rode todas as células do Notebook com exceção da última, que serve para parar o servidor quando ele já estiver em funcionamento.
- A célula `Túnel CloudFlare (Efêmero)` deve ser rodada antes de subir o servidor e deve fornecer um domínio como saída. Caso a saída seja vazia, tente rodar ela novamente.
- Após isso, rode a célula do servidor.

### Monitor de transcrição - Monitor.py

- Com o servidor configurado, o script do monitor necessita de um ambiente python local.
- Rode `python -m venv .env && source .env/bin/activate`
- Instale a única dependência externa `pip install websocket-client`.
- Rode `python monitor.py <DOMINIO>/ws/get`

### Dispositivo ESP32

O modelo de ESP32 usado nesse projeto foi o DEVKIT-V1

Para a montagem do dispositivo conecte o `VCC` do módulo microfone ao `3,3V` do ESP32 e ligue o `GND` de ambos também. Para o pino `OUT` do microfone, ele deverá ser conectado no GPIO pino 34 do ESP32.

Nós recomendamos o uso do PlatformIO + VSCode para a compilação e transferência do código.

Antes de compilar, o arquivo `secrets.h.example` deve ser modificado de acordo com as credenciais e domínio que estiverem disponíveis, além de ser renomeado apenas para `secrets.h`.

Após isso compile, envie o código para a placa e monitore os sinais no monitor Serial para garantir que tudo funcionou.

---

Uma vez que o dispositivo microfone esteja transmitindo adequadamente e o Monitor de transcrição esteja sinalizando a conexão com o servidor e microfone, basta dizer algo e testar o sistema de transcrição.

## Equipe

Pedro Rickson Fernandes Aragão </br>
Rafael de Sousa Fideles
