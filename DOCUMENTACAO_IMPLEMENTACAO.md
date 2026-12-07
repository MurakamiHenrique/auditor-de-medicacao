# Documentação completa da implementação

Este documento explica o código do Auditor Visual de Medicação (versão 2.0.0, MVP autônomo) e serve como guia de revisão antes da montagem com o ESP32-CAM e a caixa de medicamentos.

## Objetivo e escopo

O equipamento observa um **porta-comprimidos semanal sem tampas** (7 compartimentos, domingo a sábado) e, **uma vez por dia**, no horário configurado, compara o **compartimento do dia** com a referência calibrada dele vazio: qualquer objeto que apareça nele é tratado como dose. O processamento e a decisão ocorrem no ESP32. O resultado é enviado ao cuidador pelo Telegram. Depois de configurado, o aparelho funciona apenas ligado a uma fonte, sem computador. A retirada visual não comprova a ingestão, não identifica medicamentos e não reconhece pessoas.

A agenda arma sozinha quando há hora válida (SNTP), câmera e calibração. A retirada só é confirmada depois de a dose ter sido vista na janela e de duas observações consecutivas de vazio. Uma cena ambígua, instável, escura, saturada ou encoberta gera resultado inconclusivo ou falha, nunca uma retirada automática.

## Base do projeto e revisão de escopo

`Documentacao/Tarefa 02 - Turma 3.docx` é a especificação consolidada original. Para o projeto final, o grupo revisou o escopo:

- O aparelho deve operar sem computador. O PC só cadastra Wi-Fi, Telegram, horário, compartimentos e calibração.
- A hora vem de Wi-Fi + SNTP, em vez de ser ajustada pela serial a cada boot.
- A verificação é diária e rearma sozinha, em vez de exigir rearmamento manual.
- O cuidador é avisado pelo Telegram, com foto do organizador. Não há buzzer nem botão.
- Uma dose por dia, no compartimento do dia da semana (identificação binária presente/ausente). Um dia sem compartimento marcado não é verificado; uma caixa de um compartimento reposta todo dia usa a mesma ROI nos 7 dias.

O projeto usa o driver oficial [esp32-camera](https://github.com/espressif/esp32-camera), que suporta ESP32 e OV2640. Não há CNN nem pesos artificiais: o classificador é uma comparação explicável e embarcada.

## Hardware

A placa RoboCore tem ESP32 clássico, câmera OV2640, Wi-Fi com antena integrada e gravador USB. A página comercial não fornece a pinagem definitiva da câmera nem informa PSRAM. O perfil `0` deixa a câmera desativada; o perfil `1` usa a pinagem AI Thinker e o `2`, a WROVER KIT (`main/camera.cpp`). A PSRAM é usada se existir, mas não é exigida. Alimente com fonte 5 V de pelo menos 2 A.

## Organização do código

- `components/auditor/core.cpp`: validação, visão, cálculo da próxima janela diária e máquina de estados, sem dependência de hardware.
- `components/auditor/include/auditor.hpp`: tipos, parâmetros e API do núcleo.
- `main/camera.cpp`: perfis, captura JPEG, decodificação RGB888, luminância e cópia do último JPEG para as fotos.
- `main/storage.cpp`: persistência NVS da configuração e calibração, com versão (2) e checksum.
- `main/network.cpp`: Wi-Fi em modo estação com reconexão por backoff, credenciais em NVS e SNTP (UTC−3).
- `main/notify.cpp`: tarefa do Telegram com fila, novas tentativas, `sendMessage` e `sendPhoto` por HTTPS.
- `main/events.cpp`: eventos JSON na serial, compartilhados pelos módulos.
- `main/app_main.cpp`: inicialização, agenda diária, comandos JSON, calibração, transições e textos dos avisos.
- `tools/panel.py`: painel Tkinter com abas de câmera, agenda e Wi-Fi/Telegram, snapshots, marcação dos 7 compartimentos e logs.
- `tools/console.py`: console serial sem interface gráfica.
- `tools/evaluate.py`: rótulos humanos, matriz de confusão e metas.
- `tools/build.py`: compilação e upload no Windows, macOS e Linux (`tools/build.ps1` é um atalho no Windows).
- `tests/core_tests.cpp` e `tests/test_tools.py`: testes automatizados.
- `docs/`: arquitetura, hardware, protocolo, validação e verificação.

## Inicialização

O firmware inicializa NVS, lê a configuração, prepara a UART0 em 115200 8N1 e a fila de comandos, e inicia a câmera (perfis 1 ou 2) **antes** do Wi-Fi, para que os buffers DMA encontrem RAM interna contígua. Em seguida, sobe o Wi-Fi, o SNTP e a tarefa do Telegram, emite `boot` (com o motivo do reinício) e entra no laço principal, vigiado pelo watchdog de tarefas (30 s, reinicia a placa).

Configuração, calibração e credenciais sobrevivem ao reset; hora, resultado e verificação em andamento não. Após o SNTP, a agenda arma sozinha. Quando a agenda arma, ou após 2 minutos, o cuidador recebe 🔌 “Auditor ligado”, com o motivo do reinício, eventuais pendências (sem hora, câmera indisponível, sem calibração) e a próxima verificação.

Os registros NVS (configuração em `config`, referência de cada dia em `cal0`…`cal6`) possuem versão e checksum FNV-1a. Erro de leitura, versão ou checksum não apaga a memória automaticamente: o firmware volta aos padrões e informa o erro; uma referência danificada só descalibra o seu dia. Alterar o perfil ou qualquer compartimento apaga todas as referências, porque o entorno de cada uma depende da posição de todos.

## Pipeline de visão

A câmera captura JPEG QVGA, 320 × 240, com um framebuffer na PSRAM (32 KB). O primeiro buffer de cada leitura é descartado. O JPEG é decodificado para RGB888 em 230.400 bytes (PSRAM) e convertido para cinza com `gray = (77*R + 150*G + 29*B) >> 8`. Cada leitura usa dois quadros consecutivos, guardados na PSRAM; todos os compartimentos analisados numa leitura usam o mesmo par. O JPEG original (até 32 KB) é guardado como foto da última leitura. Sem PSRAM a câmera não inicia.

Cada compartimento (ROI do dia) deve estar dentro da imagem, ter no mínimo 16 × 16 pixels e ocupar no máximo 75% da cena. Ele é reduzido a 32 × 32 por médias de blocos (num compartimento estreito, uma célula pode ser um só pixel). Até 192 pontos fora de **todos** os compartimentos acompanham o entorno e ajudam a rejeitar deslocamento e mudança global de iluminação; doses postas ou tiradas nos outros dias não alteram o entorno.

A classificação compara a leitura com **uma única referência, o compartimento vazio**:

- remove-se a mudança global de brilho (diferença mediana, `offset`);
- uma célula mudou quando difere do vazio mais que `max(change, ruído + margin)`;
- **presente** quando o maior grupo de células fortes (diferença acima do dobro do limiar) que sobrevivem à erosão em cruz tem pelo menos `min_cells`; **vazio** quando não passa de `min_cells/2`; o meio é inconclusivo. Reflexos fracos e linhas de bordas deslocadas não formam esse grupo;
- inconclusivo também com imagem escura/saturada, entorno diferente do vazio ou `offset` acima de `context_distance`.

Assim, qualquer comprimido em qualquer posição é reconhecido. A estabilidade entre quadros e o entorno usam a média das diferenças.

## Calibração

“Calibrar VAZIO” (organizador todo vazio) coleta cinco quadros; o primeiro define a cena e, em cada compartimento marcado, os seguintes precisam permanecer próximos dele. A referência de cada dia é a média dos cinco, e o ruído é o pior percentil 99 de cada quadro contra essa média. “Conferir comprimidos” (`label=present`) coleta cinco quadros com as doses e lista os dias com comprimido, vazios e inconclusivos; nada é salvo. Ao atualizar de um firmware de um compartimento (NVS versão 3), perfil, agenda e limiares são mantidos, a ROI antiga é usada nos 7 dias e é preciso calibrar o VAZIO de novo (a resolução mudou).

Padrões: nenhum compartimento marcado, perfil `0`, horário `08:00`, janela de 60 s, intervalo de 5 s, observação extra após alerta de 1800 s, duas confirmações, `change` 20, `margin` 8, `min_cells` 12, distância de contexto 20 e estabilidade 8. Para uso real, uma tolerância de 30 min (`window_s=1800`) é mais adequada que os 60 s de demonstração.

## Agenda e máquina de estados

```text
IDLE -> ARMED -> MONITORING -> REMOVED
                           \-> NOT_LOADED
                           \-> FAULT
                           \-> ALERT -> LATE_REMOVED
(qualquer resultado) -> ARMED (dia seguinte, automaticamente)
```

`next_window_offset` calcula, a partir da hora local, quanto falta para a janela do dia. O valor é negativo quando a janela de hoje está aberta: nesse caso, depois de um boot ou de uma reconfiguração, a janela é retomada com o tempo restante. Depois de concluída, a janela do mesmo dia nunca é repetida. Os prazos ativos usam milissegundos monotônicos de 64 bits.

Dentro da janela:

- A presença da dose precisa ser vista.
- Vazio persistente depois da presença resulta em `removed`; sem presença, em `not_loaded`.
- No fim da janela, uma observação `present` recente leva a `alert`; qualquer outro caso, a `fault`.
- Em `alert`, a observação continua por `late_s`, e uma retirada confirmada nesse período resulta em `late_removed`.
- Uma leitura concluída depois do fim não confirma retirada.
- Uma lacuna maior que `interval_s + 2 s` quebra a sequência de vazios.

## Avisos ao cuidador

O início da janela (⏰) e cada resultado geram um aviso no Telegram com a foto JPEG 320 × 240 da janela atual (a cópia fica na PSRAM enquanto aguarda o envio). Os avisos informam o dia do compartimento (“Dose de **segunda-feira**, 08:00”). A tarefa de envio roda separada do laço de captura, aguarda o Wi-Fi, tenta até 20 vezes com espera crescente (até 5 min) e não repete erros 4xx, que indicam token ou chat errado. A fila guarda até 8 mensagens. Os avisos de teste (`arm` com `delay_s`) são marcados `[TESTE]`.

## Protocolo USB

Comandos são JSON Lines terminados por LF, com no máximo 511 bytes:

- `status`, `time`, `set`, `calibrate`, `clear_calibration`, `snapshot`, `sample`, `arm`, `cancel`;
- `wifi`, `telegram` e `test_notify`.

```json
{"cmd":"wifi","ssid":"casa","password":"segredo123","id":1}
{"cmd":"telegram","token":"123456:ABC...","chat_id":"987654321","id":2}
{"cmd":"set","profile":1,"rois":[[10,60,42,110],[52,60,42,110],[94,60,42,110],[136,60,42,110],[178,60,42,110],[220,60,42,110],[262,60,42,110]],"id":3}
{"cmd":"calibrate","label":"empty","id":4}
{"cmd":"calibrate","label":"present","id":5}   (opcional: só confere o contraste)
{"cmd":"set","hour":8,"minute":0,"window_s":1800,"enabled":true,"id":6}
{"cmd":"arm","delay_s":10,"id":7}
```

Durante uma verificação, somente `status` e `cancel` são aceitos. Os eventos são `boot`, `status`, `observation`, `transition`, `notify`, `wifi`, `clock`, `reply` e `image`. A senha do Wi-Fi e o token nunca são ecoados; o painel os mascara no histórico. Detalhes em [docs/PROTOCOLO.md](docs/PROTOCOLO.md).

## Compilação e gravação

Versões fixadas: PlatformIO 6.1.18, espressif32 6.11.0, ESP-IDF 5.4.1 e esp32-camera 2.0.16. Flash de 4 MB, modo DIO.

```bash
python3 -m venv .venv                     # Windows: python -m venv .venv
.venv/bin/python -m pip install platformio==6.1.18 -r tools/requirements.txt
.venv/bin/python tools/build.py           # Windows: .\.venv\Scripts\python.exe tools/build.py
.venv/bin/python tools/build.py upload
```

Ao mudar `sdkconfig.defaults`, apague `sdkconfig.esp32cam` antes de compilar. O último build gerou cerca de 66 KB de RAM estática e 1,19 MB de aplicação em flash.

## Testes realizados

Os testes C++ compilam o mesmo núcleo do firmware e cobrem:

- ROI, imagens inválidas e cenas escuras/saturadas;
- referência vazia, comprimido pequeno, diferente, deslocado e duplo, migalha, mudança de luz, ruído, instabilidade e oclusão sintética;
- cálculo da próxima janela, inclusive virada de meia-noite e retomada;
- `not_loaded`, `alert` com retirada tardia, persistência temporal, atrasos e prazos.

Os testes Python cobrem fragmentação serial, ruído do bootloader, JSON inválido, snapshot, rótulos duplicados, boots múltiplos e mascaramento de segredos. O resultado está registrado em `docs/VERIFICACAO.md`: 302 verificações C++, 6 testes Python e compilação ESP32 aprovados. Wi-Fi, SNTP, Telegram, pinagem e acurácia óptica só podem ser verificados na placa.

## Pendências e limitações

Ainda precisam ser feitos na placa real:

- conferência de PSRAM e da pinagem;
- conexão Wi-Fi, SNTP e entrega no Telegram;
- heap mínimo com Wi-Fi + TLS + câmera;
- calibração da caixa;
- ensaios ópticos (30 presentes, 30 vazias, 10 oclusões);
- 20 ciclos;
- operação sem computador por pelo menos dois dias seguidos.

Limitações conhecidas:

- O aviso depende de Wi-Fi e da internet.
- Não há alerta local, RTC nem bateria.
- A hora tem UTC−3 fixo.
- A iluminação depende do ambiente.
- A NVS não é criptografada.
- A foto tem 320 × 240; com o organizador inteiro na imagem, cada compartimento aparece pequeno.
- O algoritmo não identifica medicamentos; reflexos, sombras, tampas, baixo contraste e comprimidos pequenos podem causar `unknown`.
- A classificação não comprova ingestão.

## Documentos complementares

- [README.md](README.md): instalação, bot do Telegram, configuração e uso diário.
- [docs/ARQUITETURA.md](docs/ARQUITETURA.md): rastreabilidade dos requisitos.
- [docs/HARDWARE.md](docs/HARDWARE.md): montagem, pinagem e alimentação.
- [docs/PROTOCOLO.md](docs/PROTOCOLO.md): protocolo serial completo.
- [docs/VALIDACAO.md](docs/VALIDACAO.md): ensaios de bancada.
- [docs/VERIFICACAO.md](docs/VERIFICACAO.md): resultados de software.
