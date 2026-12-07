# Arquitetura e rastreabilidade

## Base documental e decisões

`Tarefa 02 - Turma 3.docx` é o texto consolidado e detalha os requisitos RF01–RF12/RNF01–RNF11. `Projeto_Auditor_Visual_Medicacao.docx` e a apresentação descrevem o protótipo inicial. `Documento de Proposta PCS-USP_.docx` descreve uma alternativa anterior com CNN, RTC, deep sleep e outra placa; essa arquitetura não é exigida pelo escopo mínimo consolidado e não cabe na lista atual de materiais. Os PDFs ESP32 são referências gerais do chip e de Bluetooth, não esquemas da câmera da placa comercial. Bluetooth não é usado.

A implementação troca o ESP32-S3 pelo ESP32 clássico escolhido pelo grupo. **Revisão de escopo (MVP autônomo, 10/2026):** o aparelho deve funcionar apenas ligado a uma fonte, sem computador. O computador só configura (Wi-Fi, Telegram, horário, ROI e calibração). A hora vem do SNTP, a verificação é diária e automática, e o cuidador é avisado pelo Telegram, com foto do organizador. Buzzer e botão saíram do escopo por decisão do grupo: o aviso é remoto. O MVP observa um porta-comprimidos semanal sem tampas (7 compartimentos, domingo a sábado), uma dose por dia: cada verificação analisa só o compartimento do dia, com resultado binário (dose presente/ausente). Nenhum modelo de IA pré-treinado foi apresentado como classificador de medicamentos.

## Fluxo

```mermaid
flowchart LR
    USB[Painel ou console USB<br/>só configuração] --> Q[Fila de comandos]
    Q --> APP[Aplicação ESP-IDF]
    NVS[(Configuração, referências,<br/>Wi-Fi e Telegram em NVS)] <--> APP
    WIFI[Wi-Fi STA] --> SNTP[SNTP UTC-3]
    SNTP --> SCHED[Agenda diária]
    SCHED --> FSM
    CAM[OV2640 / esp32-camera] --> GRAY[Decodificação JPEG e cinza]
    GRAY --> ROI[Compartimento do dia 32 x 32 e entorno]
    ROI --> VIS[Distâncias e rejeição de cena]
    VIS --> FSM[Máquina de estados]
    APP --> FSM
    FSM --> NOTIFY[Fila de avisos<br/>tarefa Telegram]
    CAM -. último JPEG .-> NOTIFY
    NOTIFY --> WIFI
    WIFI --> TG[api.telegram.org<br/>celular do cuidador]
    FSM --> LOG[Eventos serial]
```

O núcleo em `components/auditor` não depende de FreeRTOS, câmera ou relógio de parede: recebe a hora local em segundos e o dia da semana para calcular a próxima janela e o compartimento (`next_window_offset`, `next_check`) e trabalha com milissegundos monotônicos na máquina de estados (`Cycle`). `main/camera.cpp` é o único proprietário do driver e guarda o último JPEG analisado. `main/storage.cpp` guarda a configuração numa chave NVS e a referência de cada compartimento noutra (`cal0`…`cal6`). `main/network.cpp` mantém o Wi-Fi com reconexão por backoff e o SNTP. `main/notify.cpp` envia ao Telegram numa tarefa própria, com fila e novas tentativas, para que o HTTPS nunca atrase as capturas. `main/app_main.cpp` serializa comandos, aquisição, agenda e transições; uma segunda tarefa recebe bytes UART. As gravações NVS ocorrem só ao configurar/calibrar, nunca em cada quadro. O watchdog de tarefas reinicia a placa se o laço principal travar; o aviso de boot informa o motivo.

## Visão

A captura usa JPEG QVGA (320 × 240) com um único framebuffer na PSRAM: com o organizador inteiro na imagem, cada compartimento fica com cerca de 40 × 60 pixels, o que a QQVGA (160 × 120) não oferece. O primeiro buffer é descartado a cada captura para evitar reutilização de uma imagem anterior. Antes de decodificar, confere-se o tamanho do JPEG, limitando a saída ao buffer RGB. A imagem é convertida em cinza com pesos inteiros; dois quadros consecutivos ficam na PSRAM e todos os compartimentos são julgados sobre o mesmo par. O recorte de cada compartimento é reduzido por médias de blocos a 1024 intensidades (num compartimento estreito, uma célula pode ser um único pixel); uma grade de até 192 pontos (médias 9 × 9) acompanha o entorno, **excluindo todos os compartimentos**, para que doses postas ou tiradas nos outros dias não pareçam mudança de cena. A prévia enviada pela USB tem metade da resolução, para não ocupar a serial por ~9 s.

A classificação usa **uma única referência: o compartimento vazio**. Qualquer coisa que apareça nele, de qualquer formato e em qualquer posição, é dose. Assim, outro comprimido ou o mesmo comprimido deslocado continuam sendo reconhecidos, sem treinamento:

1. Subtrai-se de cada célula a diferença mediana entre a leitura e o vazio (`offset`), que corresponde a uma mudança global de brilho. Uma dose ocupa menos da metade da ROI e não move a mediana.
2. Uma célula “mudou” quando difere do vazio por mais de `max(change, ruído + margin)` níveis (padrão: 20). O ruído é o percentil 99 das diferenças medido nos cinco quadros da calibração.
3. Uma célula é **forte** quando a diferença passa do dobro do limiar. Só contam as células fortes cujas quatro vizinhas também são fortes (erosão em cruz): um comprimido é sólido, enquanto um reflexo fraco ou a borda de uma parede deslocada 1–2 pixels forma, no máximo, uma linha de duas células, que desaparece. Agrupam-se as células restantes (conectividade 4). **Presente:** maior grupo com pelo menos `min_cells` células (padrão 12). **Vazio:** maior grupo de no máximo `min_cells/2`. O intervalo entre os dois é inconclusivo. Nas leituras reais de 23/10 (organizador semanal), as cápsulas deram 63–86 células e os compartimentos esvaziados 0, inclusive com a leitura deslocada 1–2 células (no máximo 7); o critério anterior, sem contraste nem erosão, chegava a 40 células num compartimento vazio e não confirmava a retirada. Essas leituras estão em `tests/data/organizer_cells.txt` e fazem parte dos testes.
4. A leitura é inconclusiva se a imagem estiver escura ou saturada, se o entorno diferir do vazio mais que `context_distance` ou se o `offset` passar desse limite (cena ou luz mudou).

Os erros tendem ao lado seguro: uma mão parada ou uma sombra parecem “dose presente” e geram um alerta a mais, nunca uma retirada falsa. Na bancada (11/10/2026), as leituras de vazio ficaram com diferença ~10, e três situações com comprimido (o calibrado, outra cápsula e o calibrado deslocado) ficaram entre 36 e 46. O método anterior, que comparava com uma foto “cheio” e uma “vazio”, classificou as duas últimas como inconclusivas: para ele, “presente” significava “este comprimido nesta posição”. A estabilidade entre quadros usa a média das diferenças, adequada para movimento.

Cada observação adquire dois quadros e exige estabilidade espacial entre eles. A calibração do vazio agrega cinco quadros comparados ao primeiro e mede o ruído; “Conferir comprimido” apenas confirma que uma dose se destaca, sem salvar nada. A persistência de vazio é avaliada novamente entre observações da agenda. Esses mecanismos reduzem a influência de mãos e movimento, mas não garantem rejeição universal: uma oclusão que deixe o compartimento com aparência de vazio pode confundir o método. O teste óptico independente é obrigatório antes de atribuir desempenho.

## Agenda e resultados

A agenda é diária e automática. Quando nada está pendente e há hora válida, câmera e calibração, a aplicação converte a próxima ocorrência do horário civil em uma janela monotônica `[início, fim]` e arma o ciclo. A deriva entre o relógio monotônico e o SNTP é de poucos segundos por dia; a janela de cada dia é recalculada a partir do relógio civil. Se o aparelho liga com a janela de hoje aberta, ela é retomada com o tempo restante. Depois de concluída, a janela do mesmo dia nunca é repetida.

A presença da dose é verificada dentro da janela, não no armamento: o cuidador repõe a dose a qualquer momento antes do horário. Retirada (`removed`) exige a dose ter sido vista e depois `confirmations` leituras vazias consecutivas. Vazio persistente sem presença vista resulta em `not_loaded` (dose não reposta ou retirada antes da hora). O próximo intervalo conta da conclusão da leitura, sem rajadas de recuperação após lentidão. Capturas concluídas depois do limite não podem confirmar retirada. Um intervalo entre observações maior que o configurado mais 2 s quebra a sequência de confirmação.

No fim da janela, somente uma observação recente `present` permite `alert`; qualquer ausência de evidência ou um vazio ainda não confirmado resulta em `fault`. “Recente” significa até intervalo + 2 s. Em `alert`, a observação continua por `late_s`; uma retirada confirmada nesse período resulta em `late_removed`. `duration_ms` mede o custo completo de cada leitura para conferir RNF02.

O início da janela e cada resultado geram um aviso no Telegram com a foto da janela atual: no ⏰, a primeira leitura (dose no lugar); nos resultados, a última leitura analisada. Uma foto anterior à janela nunca é enviada. Mensagens aguardam o Wi-Fi e são reenviadas com espera crescente. Após reset, a configuração continua salva; hora e verificação em andamento não: o aparelho espera o SNTP e nunca deduz retirada no período desligado.

## Requisitos

| Requisito | Implementação / limite |
|---|---|
| RF01 | `set`, `wifi`, `telegram`; painel/console USB só para configurar |
| RF02 | **Alterado:** uma ROI por dia da semana, referência vazia de cada compartimento (média de cinco quadros) e ruído medido, em NVS |
| RF03 | Agenda diária automática a partir do SNTP; captura periódica durante a janela |
| RF04 | `classify`: presente (mancha forte e sólida ≥ `min_cells`), vazio, inconclusivo; vazio isolado não é resultado de retirada |
| RF05 | Presença vista na janela, persistência temporal e rejeição de cena; vazio sem presença vira `not_loaded` |
| RF06 | **Alterado:** aviso remoto pelo Telegram com foto, em vez de alerta sonoro local (decisão do grupo, sem buzzer) |
| RF07 | **Alterado:** sem botão; estados pela serial e pelo Telegram. Não há reconhecimento que vire retirada |
| RF08 | Eventos JSONL na serial (quando conectada) e resultados diários no Telegram |
| RF09 | Falha de captura gera inconclusivo/`fault` com aviso; sem hora a agenda não arma; câmera é reiniciada fora da janela |
| RF10 | **Alterado:** NVS; após reset a hora volta pelo SNTP e a agenda se rearma sozinha. Não infere retirada no período desligado |
| RF11 | **Alterado:** rearmamento automático diário; a presença é verificada na janela seguinte |
| RF12 | **Obrigatório no MVP:** Telegram por Wi-Fi. Sem rede, captura e decisão continuam e os avisos ficam na fila |
| RNF01 | Aquisição, classificação, agenda e decisão no ESP32 clássico |
| RNF02 | Instrumentação implementada; tempo precisa ser medido na placa |
| RNF03 | Avaliador de logs + ensaio de bancada; metas não presumidas |
| RNF04 | Registro de condições de ensaio no protocolo de validação |
| RNF05 | **Alterado:** a decisão independe da rede; o aviso ao cuidador depende do Wi-Fi e é reenviado quando ele volta |
| RNF06 | Heap mínimo (`min_heap`) no status, watchdog e protocolo de 20 ciclos; ensaio real pendente |
| RNF07 | Fonte USB 5 V / 2 A recomendada (Wi-Fi + câmera); brownout é informado no aviso de boot |
| RNF08 | Roteiro de configuração no README; estados no painel e no Telegram |
| RNF09 | **Alterado:** processamento local; foto 320 × 240 do organizador enviada só ao chat do cuidador, no início da janela e em cada resultado |
| RNF10 | Núcleo, câmera, NVS, aplicação e ferramentas separados; testes e CI |
| RNF11 | Placa + caixa; sem compras eletrônicas adicionais pressupostas |

## Fontes técnicas

- [ESP32 Camera Driver](https://github.com/espressif/esp32-camera/tree/v2.0.16): aquisição OV2640/ESP32.
- [Suporte de chips e placas ESP-VISION](https://docs.espressif.com/projects/esp-vision/en/latest/esp32p4/target-support/index.html): a tabela consultada não inclui ESP32 clássico.
- [System Time ESP-IDF](https://docs.espressif.com/projects/esp-idf/en/v5.4.2/esp32/api-reference/system/system_time.html): relógio civil e timers internos.
- [Plataforma PlatformIO 6.11.0](https://github.com/platformio/platform-espressif32/blob/v6.11.0/platform.json): distribuição do ESP-IDF 5.4.1.
- [RoboCore, módulo escolhido](https://www.robocore.net/wifi/esp32-cam-com-gravador-integrado): características e limitações da placa comercial.

Consulta em 25/09/2026. A versão de cada dependência é fixada no projeto; links `latest` servem para justificar a escolha, não para resolver builds implicitamente.
