# Guia técnico do firmware mestre

[Índice da documentação](README.md) · [Conceitos e periféricos](conceitos.md)

Este guia descreve o comportamento implementado em `firmware/mestre-s3` no estado atual do código. A [arquitetura](arquitetura.md) explica a separação entre módulos e a [pinagem geral](pinagem.md) detalha as ligações elétricas. Os valores abaixo são **definições de firmware**; a montagem física e os níveis elétricos precisam ser conferidos na bancada.

## Escopo e fluxo de dados

O alvo é o ESP32-S3-WROOM-1-N16R8, com 16 MiB de flash e 8 MiB de PSRAM Octal. O mestre lê a contagem bruta do ADC, tensão e corrente pelo INA228, movimento pelo MPU6050 e deslocamento de dois encoders. A tarefa `telemetria` reúne as leituras em `DadosTelemetriaVeiculo`, publica a amostra local consultada pelos relatórios, envia os quadros aos dois satélites e entrega amostras ao registro em SD. A fonte padrão fica em [`simulacao.h`](../firmware/mestre-s3/include/nucleo/configuracao/simulacao.h) e pode ser trocada temporariamente pelo painel da equipe. Consulte [a composição em `main.cpp`](../firmware/mestre-s3/src/main.cpp), [o modelo interno](../firmware/mestre-s3/include/nucleo/dados_telemetria_veiculo.h) e [a configuração da placa](../firmware/mestre-s3/include/nucleo/configuracao/placa.h).

Cada módulo tem sua implementação em `src/` e seu cabeçalho em `include/`, com a mesma estrutura de pastas.

| Local | Responsabilidade |
|---|---|
| [`main.cpp`](../firmware/mestre-s3/src/main.cpp) | Composição, ordem de partida, tolerância a falhas e confirmação ou rejeição de OTA no boot. |
| [`include/nucleo`](../firmware/mestre-s3/include/nucleo) | Cabeçalhos de base, incluindo o destino UART e o relógio monotônico. |
| [`include/nucleo/configuracao`](../firmware/mestre-s3/include/nucleo/configuracao) | Valores padrão do mestre, separados por assunto. |
| [`gerenciadores`](../firmware/mestre-s3/src/gerenciadores) | Acesso a UART, I²C, PCNT, SD, Wi-Fi, indicadores e OTA local via ESP-IDF. |
| [`dispositivos/entradas`](../firmware/mestre-s3/src/dispositivos/entradas) | Leitor ADC e pedal, chave de marcha, encoders, INA228 e MPU6050. |
| [`dispositivos/saidas`](../firmware/mestre-s3/src/dispositivos/saidas) | DAC MCP4725, saídas digitais do veículo e tela SSD1306. |
| [`servicos/veiculo`](../firmware/mestre-s3/src/servicos/veiculo) | Ciclo de aquisição e pausa de sensores, aceleração, odômetro, simulador e controle do veículo. |
| [`servicos/comunicacao`](../firmware/mestre-s3/src/servicos/comunicacao) | Enlace, telemetria e comandos UART, sessões Wi-Fi e relógio HTTP. |
| [`servicos/historico`](../firmware/mestre-s3/src/servicos/historico) | Registro e backup no SD e envio de CSV ao Google. |
| [`servicos/manutencao`](../firmware/mestre-s3/src/servicos/manutencao) | OTA do mestre e dos satélites, diagnóstico e supervisão. |
| [`servicos/interface_local`](../firmware/mestre-s3/src/servicos/interface_local) | Terminal, OLED, sinalização e relatórios. |

Consulte a [arquitetura](arquitetura.md) para os contratos entre os módulos e os fluxos de recuperação.
A lista de fontes do Mestre fica em [`src/CMakeLists.txt`](../firmware/mestre-s3/src/CMakeLists.txt).

## Pinout do mestre

Fonte canônica dos GPIOs: [`placa.h`](../firmware/mestre-s3/include/nucleo/configuracao/placa.h). O barramento UART usa 3,3 V, 8N1 e 500.000 baud conforme [`configuracao_enlace_uart.h`](../firmware/compartilhado/protocolos/configuracao_enlace_uart.h). Mestre e satélites compartilham GND.

| Função | Interface | GPIO mestre | Observação |
|---|---|---|---|
| Leitura do pedal Hall | ADC1 | 5 | A leitura do pedal é calibrada e usada pelo serviço de controle. |
| Seletor L/H e ré | GPIO | 7 / 6 / 4 | Entradas ativas em nível baixo. |
| Encoder esquerdo A/B | PCNT | 17 / 18 | Saídas NPN exigem pull-ups externos para **3,3 V**. |
| Encoder direito A/B | PCNT | 8 / 9 | Mesma exigência de pull-ups. |
| MPU6050, INA228, SSD1306 e MCP4725 SDA/SCL | I²C0 | 16 / 15 | 400 kHz. MPU em `0x68` ou `0x69` com AD0 alto, INA em `0x40`, tela em `0x3C` ou `0x3D` e DAC em `0x60`. |
| LEDs vermelho, verde e amarelo | GPIO | 10 / 11 / 12 | Três saídas independentes. O GPIO 12 é `LED_BLUE_CMD` no esquema. |
| LED RGB integrado | RMT | 48 | Pode ser desligado em Comandos → Desenvolvedor → Mestre → Sinalização. |
| Buzzer passivo | PWM/LEDC | 38 | Acionamento externo recomendado na pinagem geral. |
| UART2 visitantes TX/RX | UART | 19 / 20 | Cruzar TX com RX do satélite. |
| UART1 equipe TX/RX | UART | 40 / 39 | Cruzar TX com RX do satélite. |
| Modos A/B, ré, relé de tração | GPIO | 14 / 13 / 47 / 21 | O relé fecha o contato normalmente aberto quando o controle autoriza. |
| microSD CLK/MOSI/MISO/CS | SPI2 | 2 / 42 / 1 / 41 | Módulo alimentado em 3,3 V. Sondagem a 400 kHz e operação com limite de 2 MHz. |

Os GPIOs 33 a 37 ficam reservados para a PSRAM Octal do módulo N16R8. O SD e o barramento de encoders devem ser validados no hardware montado; a tabela registra a configuração de software. A [pinagem geral](pinagem.md) inclui recomendações de alimentação e ligação.

O Mestre usa UART0 para o console. Os GPIOs 19/20 ficam dedicados à UART de Visitantes; para console ou gravação por cabo, use a porta USB–UART da placa.

## Partida, degradação e recuperação

[`app_main`](../firmware/mestre-s3/src/main.cpp) verifica primeiro a flash de 16 MiB. Flash incompatível interrompe a partida. PSRAM ausente ou com tamanho inesperado gera aviso e os recursos opcionais tentam RAM interna. O Mestre coloca as saídas em estado seguro antes de inicializar a tela e a sinalização. Em seguida prepara NVS, supervisão, aquisição e controle. A telemetria local começa antes do enlace e da montagem do SD. A montagem inicial mantém a restauração do backup antes dos serviços que usam a configuração persistente. A NVS é preservada quando precisa de manutenção, pois contém odômetro e perfis Wi-Fi.

Falhas de NVS, supervisão essencial ou inicialização do controle provocam rejeição da imagem e reinício. O controle inicia desarmado. A janela de armamento começa após o Mestre terminar de preparar os serviços de Wi-Fi, UART, SD, telemetria e diagnóstico. A disponibilidade de rede externa não é requisito para armar. A tração exige pedal válido e solto, DAC em zero, odômetro válido, marcha selecionada e saídas disponíveis. O MPU6050 é usado para telemetria. O Mestre tenta novamente iniciar os enlaces UART e remontar o SD em seus intervalos de recuperação. Uma imagem OTA pendente exige sinais recentes de progresso do controle ao final de 15 s de validação. Um reinício antes da confirmação aciona o rollback do bootloader. Depois da confirmação, o veículo pode armar enquanto a observação continua. Até completar 5 min, três reinícios por panic ou watchdog também solicitam rollback. A contagem usa memória RTC e se perde após corte total de energia. [`main.cpp`](../firmware/mestre-s3/src/main.cpp) e [`guarda_rollback_ota.h`](../firmware/mestre-s3/include/gerenciadores/guarda_rollback_ota.h).

## Aquisição e telemetria

Cada tarefa de aquisição mantém sua cadência. A telemetria mantém um retrato local
com o instante original e a validade dos sinais. OLED, diagnóstico, relatórios,
registro e UART usam esse retrato. Cada UART publica normalmente a cada **250 ms**
(4 Hz), e o registro recebe amostras a cada **100 ms**. Durante OTA de satélite, o
intervalo configurado vale para o satélite em atualização. Cada destino mantém sua
própria sequência e uma vaga para o quadro mais recente. Os comandos chegam por
evento e usam sua própria fila de transmissão.

| Serviço | Cadência nominal | Trabalho |
|---|---:|---|
| Controle | 20 ms | Lê o pedal local, verifica intertravamentos, calcula a referência e trata as saídas. |
| Odômetro | 20 ms (50 Hz) | Lê os dois contadores PCNT e atualiza distância e velocidade. |
| Aceleração | 100 ms (10 Hz) | Lê o MPU6050 e estima aceleração longitudinal com compensação de gravidade e filtragem. |
| Sensores elétricos | 100 ms (10 Hz) | Lê INA228 e coleta a última amostra bruta do pedal, trata tentativas de recuperação e processa a persistência pendente do odômetro fora do ciclo das rodas. |

O firmware usa X vertical e Y longitudinal positivo para frente no MPU6050.
Confira a orientação antes da calibração. O retrato publicado preserva as
grandezas que continuarem disponíveis quando outro sensor falhar. Consulte
[`aquisicao.cpp`](../firmware/mestre-s3/src/servicos/veiculo/aquisicao.cpp) e
[`aceleracao.cpp`](../firmware/mestre-s3/src/servicos/veiculo/aceleracao.cpp).

`USAR_TELEMETRIA_SIMULADA=false` seleciona os sensores reais na partida. A
Equipe pode mudar a fonte publicada durante a sessão. Na simulação, o estado de
carga começa em 88% e diminui 0,1 ponto percentual a cada 250 ms de tempo
real, até zerar após cerca de **3 min 40 s**. Ao zerar, movimento e corrente
simulados param. Reiniciar a sessão de simulação restaura a carga a 88%. A
aquisição física mantém sua própria programação e a simulação bloqueia a
tração. Consulte [`simulador.cpp`](../firmware/mestre-s3/src/servicos/veiculo/simulador.cpp).

### Monitor elétrico INA228

O INA228 usa o mesmo I²C do MPU6050 e da OLED, no endereço `0x40`
(A0 e A1 em GND). O driver confere os identificadores da TI e do dispositivo,
configura o shunt de **1 mΩ** e a corrente máxima esperada de **75 A**,
grava `SHUNT_CAL` e verifica a leitura de volta. A faixa diferencial é de
±163,84 mV. O ADC interno mede continuamente barramento, shunt e temperatura,
com conversões de 540 µs por canal e média de 16, cerca de 26 ms por conjunto. A tarefa de sensores elétricos lê os
resultados. A telemetria aceita a amostra elétrica por até 1 s. O sentido
positivo da corrente significa consumo. Se a instalação do shunt inverter
esse sinal, ajuste `SINAL_CORRENTE_INA228`. Consulte
[`ina228.cpp`](../firmware/mestre-s3/src/dispositivos/entradas/ina228.cpp)
e a [configuração do INA228](../firmware/mestre-s3/include/nucleo/configuracao/bateria.h).

O driver disponibiliza tensão de barramento, queda no shunt, corrente, temperatura do chip, potência, energia acumulada e carga acumulada. A potência enviada aos painéis é `VBUS × corrente`, com sinal, porque o registrador `POWER` do INA228 é **sem sinal**; corrente e potência negativas indicam regeneração. O acumulador de energia do chip também é sem sinal, enquanto o de carga é assinado. Ambos começam no reset do INA228, não persistem em desligamentos e deixam de ser considerados válidos após sinalização de transbordamento. A tela serial **Sensores → INA228** mostra também a idade da leitura e a potência sem sinal do registrador; a página de telemetria da equipe mostra queda no shunt, temperatura do chip, acumuladores e diagnóstico. Essas grandezas não são estimativas da carga restante da bateria nem da autonomia.

Uma leitura elétrica só é publicada quando a identificação, calibração, conversão pronta e dados são válidos. O bit `TELEMETRIA_ELETRICA_VALIDA` do protocolo distingue **zero medido** de valor indisponível; as páginas da equipe e de visitantes mostram tensão, corrente e potência reais apenas com esse bit. Em uma falha transitória, o Mestre conta o erro e conserva a última amostra por até 300 ms desde a leitura. Depois de três erros seguidos, invalida a amostra e tenta reinicializar o INA228 a cada 5 s. A telemetria de movimento continua. O protocolo transporta tensão até 65,535 V; leituras acima disso são rejeitadas para evitar saturação silenciosa. A instalação deve confirmar que `VBUS` está ligado ao ponto cuja tensão se deseja mostrar, que o shunt tem de fato 1 mΩ e que a corrente máxima esperada corresponde ao circuito.

O simulador sorteia uma semente por inicialização. Cada episódio de 45 s tem
seis trechos de duração e velocidade alvo variáveis: pode acelerar ou desacelerar
devagar ou rapidamente, manter quase a mesma velocidade, parar e, ocasionalmente,
usar marcha à ré. O primeiro episódio termina com uma frenagem curta para
facilitar a conferência do marcador no painel. A interpolação mantém velocidade
e aceleração contínuas nas transições. Acelerador acompanha aceleração positiva;
freio acompanha desaceleração mais forte; corrente negativa representa regeneração
somente enquanto há movimento. Tensão e potência são calculadas da mesma corrente.
A prévia local dos painéis usa o mesmo perfil. A semente é registrada uma vez no
log para reproduzir a sequência.
A dinâmica configurada altera a rapidez do trajeto; nenhuma leitura simulada
atua no veículo.

Os dois encoders de 600 P/R têm as quatro bordas de A e B contadas pelo PCNT
(2.400 contagens/giro). A configuração atual não distingue o sentido de
rotação: avanço e recuo aumentam o percurso. [`odometro.cpp`](../firmware/mestre-s3/src/servicos/veiculo/odometro.cpp)
aplica diâmetro de 0,300 m e relação encoder/roda de 1,0 em cada lado. O
percurso, o odômetro e a velocidade publicada usam a média das rodas. O
controle usa a mais rápida. O odômetro rejeita velocidades implausíveis
acima de 200 km/h por roda. O diagnóstico compara as distâncias somadas em
janelas de pelo menos 250 ms. Há divergência quando a roda de maior
deslocamento percorre pelo menos 0,05 m e a outra percorre menos de 20% disso.
Dez janelas divergentes consecutivas acionam a incoerência. A amostra das rodas
vence após 150 ms. Caso a aquisição pare ou
a velocidade seja inválida, o protocolo atual publica zero como valor de
preenchimento. Consulte a saúde dos encoders para distinguir falha de repouso.

`percurso_km` recomeça no boot e pode ser zerado manualmente. `odometro_km`
é recuperado da NVS. A cada 100 m adicionais, a tarefa de sensores tenta
gravar o total. Se a gravação falhar, aguarda 30 s para nova tentativa. Após
perda de alimentação, a recuperação parte da última gravação bem-sucedida.
Ajuste diâmetros, relações e limiares à mecânica em
[`odometro.h`](../firmware/mestre-s3/include/nucleo/configuracao/odometro.h).

[`telemetria_uart.cpp`](../firmware/mestre-s3/src/servicos/comunicacao/telemetria_uart.cpp) envia o mesmo retrato a equipe e visitantes, com fila de transmissão por UART. O [protocolo v5](../firmware/compartilhado/protocolos/protocolo_telemetria.h) define pacote de 122 bytes, carga de 115 bytes, CRC-16/CCITT-FALSE e confirmação de 20 bytes. Os retornos permitem medir RTT e idade da última resposta de cada satélite. [`enlace_uart.cpp`](../firmware/mestre-s3/src/servicos/comunicacao/enlace_uart.cpp) é o consumidor dos quadros de retorno e os encaminha para telemetria, comandos ou OTA. O [parser do enlace](../firmware/compartilhado/protocolos/protocolo_enlace_uart.h) distingue as três famílias de quadro.

Durante OTA de satélite, o intervalo de publicação passa por padrão a 2 s
e pode ser alterado entre 500 ms e 10 s. A aquisição física e o controle
seguem suas cadências próprias. A tarefa de telemetria seleciona o retrato
real ou simulado e o oferece ao histórico a cada ciclo. A consulta UART usa
os dados e a sequência do mesmo quadro validado. Os ajustes de publicação ficam em
[`comunicacao.h`](../firmware/mestre-s3/include/nucleo/configuracao/comunicacao.h)
e a implementação em [`telemetria_uart.cpp`](../firmware/mestre-s3/src/servicos/comunicacao/telemetria_uart.cpp).

## Estado de carga do banco

O Mestre estima SoC por interpolação linear da tensão corrigida do INA228. Para quatro baterias em série, 11,2 V por bateria correspondem a 44,8 V no banco e 13,0 V correspondem a 52,0 V. Os extremos equivalem a 0% e 100%.

A estimativa exige odômetro válido e, por padrão, pelo menos um segundo contínuo sem pulsos nos encoders habilitados. Em movimento os painéis conservam a última estimativa. Antes da primeira, o valor aparece como indisponível e o campo correspondente fica vazio no CSV. Quantidade de baterias, tensões, tempo de repouso e intensidade máxima do buzzer são editáveis em **Comandos → Desenvolvedor** e persistem na NVS do Mestre.

## Armazenamento e envio ao Google

[`gerenciadores/sd.cpp`](../firmware/mestre-s3/src/gerenciadores/sd.cpp) concentra
a montagem e o ciclo de vida do barramento SPI. O serviço em
[`registro_sd.cpp`](../firmware/mestre-s3/src/servicos/historico/registro_sd.cpp)
recebe uma amostra a cada 100 ms e grava o CSV a 10 Hz em `/sdcard/telemetria`,
mesmo quando a UART usa outro intervalo. Uma fila de 24 amostras desacopla a coleta da escrita. O arquivo ativo é
sincronizado a cada 10 s e gira após 1 h ou 8 MiB.
Se uma sincronização falhar, as linhas ainda sem confirmação entram no
contador de descartes. Na montagem, o Mestre recupera as linhas completas
dos CSVs interrompidos e separa arquivos vazios ou incompatíveis com a
extensão `.incompleto`. O envio ao Google segue para os demais CSVs quando
encontra um arquivo local incompatível.
O envio solicitado pelo terminal ou pelo painel abre uma sessão Wi-Fi e
delega a exportação a 1 Hz e a transmissão em blocos a
[`upload_google.cpp`](../firmware/mestre-s3/src/servicos/historico/upload_google.cpp).
Após confirmação nominal do Google, o registro move o CSV completo para
`/sdcard/telemetria/enviados`. Falhas preservam o arquivo para nova tentativa
e registram o resultado HTTP quando disponível.

### Cálculos de telemetria

O núcleo de telemetria reúne as leituras publicadas pela aquisição e entrega
o mesmo retrato aos consumidores. O Mestre calcula potência com a tensão e a
corrente calibradas. O consumo médio usa a energia líquida e a distância dos
intervalos com leituras válidas e aparece após 100 m de percurso válido.

Em **Comandos → Desenvolvedor → Mestre → Bateria**, configure a capacidade
útil do banco em Wh e o consumo de referência em Wh/km. A autonomia restante
usa esses valores e a última carga estimada em repouso. Os dois ajustes são
gravados na NVS. Com qualquer um em zero ou com a carga indisponível, o painel
exibe a autonomia como indisponível.

### Ensaios do veículo

Em **Comandos → Registro de telemetria → Ensaios do veículo**, informe o nome
do ensaio e os dados da sessão, como motorista, observação, piso e modalidade
(**Consumo** ou **Velocidade**). **Iniciar sessão** cria o arquivo na primeira
vez. Nas rodadas seguintes, use o mesmo nome para gravar no mesmo arquivo.
O Mestre grava a 10 Hz em `/sdcard/autonomia`, mesmo se o celular sair da rede.

**Salvar sessão** encerra a rodada atual e deixa o ensaio disponível para outra
sessão. Cada sessão também pode terminar por tempo ou distância. No CSV atual,
uma linha em branco separa as sessões. Cada bloco começa com identificação e
observação, segue com o cabeçalho e as amostras e termina com o resumo da sessão.

**Encerrar ensaio** salva a sessão em andamento, se houver, e acrescenta a tabela
de totais ao fim do CSV. O Mestre relê a tabela antes de confirmar. A partir daí,
use outro nome para iniciar um novo ensaio. Também é possível encerrar um ensaio
aberto após reiniciar o Mestre, preenchendo o mesmo nome.

| Indicador consolidado | Cálculo |
| --- | --- |
| Duração, distância, carga líquida e energia líquida | Soma das sessões concluídas com dados para cada indicador. |
| SoC consumido | Soma das variações estimadas por sessão em pontos percentuais. |
| Consumo médio | Energia líquida dividida pela distância das sessões com ambos os dados. |
| Velocidade média | Distância dividida pela duração das sessões com distância válida, incluindo o tempo parado. |
| Corrente e tensão médias | Médias ponderadas pelo tempo com leituras elétricas válidas. |
| Velocidade máxima | Maior velocidade registrada nas sessões concluídas. |

Campos sem dados ficam vazios no CSV. A tabela também informa o número de
sessões com SoC, o tempo com dados elétricos ou distância e a distância
usada no cálculo do consumo. **Baixar resultados** reúne os resumos das
sessões e a tabela final em um CSV sem as amostras. Na lista de arquivos
gravados, **Usar nome** preenche o campo com o nome de um ensaio.

Com o computador na rede da Equipe, execute `python ferramentas/baixar_autonomia.py`
no terminal para listar os testes. Passe o nome do CSV para baixá-lo, por exemplo
`python ferramentas/baixar_autonomia.py autonomia_asfalto_01.csv`.

O CSV usa o odômetro do Mestre para a distância. As médias de tensão e corrente
são ponderadas pelo tempo de leituras válidas. A energia (Wh) e a carga (Ah) são
líquidas da regeneração. O consumo médio usa Wh/km, e o SoC consumido usa a
diferença em pontos percentuais desde a primeira estimativa disponível. O SoC
depende da atualização em repouso. O CSV deixa vazios os valores instantâneos
indisponíveis. O resumo registra o tempo elétrico válido e o número de amostras.
As leituras do acelerômetro são incluídas em todos os ciclos quando disponíveis.

O Mestre grava os diagnósticos em `/sdcard/logs/esp_XXXXXXXX.log`. Em condições normais, guarda um retrato a cada 5 min. As amostras continuam sendo coletadas a 1 Hz e mantidas em memória, com 120 posições em PSRAM ou 30 em RAM interna.

O gravador reúne eventos próximos e registra até 5 s de contexto antes do primeiro e até 5 s depois do último. Em `HIST_INICIO`/ `HIST_FIM`, as linhas `HIST` e `EVENTO_LOG` seguem a ordem de ocorrência. Pedidos de parada e rearme, cortes e liberação do relé e falhas do DAC também podem aparecer primeiro como `EVENTO_PREVIO`. Use o campo `ordem` para relacionar o registro antecipado ao lote. Os eventos usam tempo desde o boot em microssegundos e incluem horário de Brasília quando o relógio está sincronizado.

Cada segmento tem cerca de 8 MiB. Ao atingir 16 MiB por sessão, o Mestre suspende retratos de rotina e mantém o registro de eventos. Se o cartão ficar indisponível, os buffers em memória têm capacidade limitada e descartes são contabilizados em `HIST_LIMITES`. Uma queda de energia pode apagar dados ainda em memória. A página da Equipe verifica o cabeçalho, o tamanho e o CRC‑32 do download antes de criar o arquivo local. As mensagens individuais do console serial continuam no terminal.

### Backup de configuração

[`backup_configuracao.cpp`](../firmware/mestre-s3/src/servicos/historico/backup_configuracao.cpp)
cuida da leitura, validação, gravação e restauração do retrato de configuração.

`/sdcard/configuracao_atual.txt` guarda sequência, checksum, odômetro, nomes de
redes, política e preferência de conexão automática do Wi-Fi, intervalo de
verificação OTA, intervalos e pausa dos relatórios e parâmetros fixos do CSV.
O firmware escreve primeiro um arquivo temporário e conclui a substituição a
cada 60 s. Uma falha permite nova tentativa após 5 s; a sequência avança somente
depois de uma gravação concluída.

Na partida, o firmware valida o checksum e escolhe o retrato íntegro mais
recente, incluindo o temporário. A restauração é seletiva:

- O odômetro volta somente se sua chave NVS estiver ausente.
- Política e preferência automática do Wi-Fi voltam somente se não existir a
  configuração de perfis na NVS.
- O intervalo OTA volta somente se sua chave NVS estiver ausente.
- Intervalos e pausa dos relatórios são reaplicados antes de iniciar o serviço;
  esses ajustes não têm persistência própria na NVS.

Os SSIDs são informativos. **O arquivo não contém senhas**, portanto não pode
recriar perfis de rede utilizáveis; depois de limpar a NVS, cadastre as
credenciais novamente. Os parâmetros fixos do CSV pertencem ao firmware e não
são reconfigurados pelo retrato. Um backup inválido não altera a configuração.
Um corte de energia pode deixar até cerca de 1 min de diferença entre o
odômetro real e o último retrato. Consulte [telemetria no Google](google.md)
para as credenciais do Web App, que também não ficam nesse arquivo.


## Wi-Fi, OTA e comandos

O rádio opera como estação sob sessões temporárias. [`wifi_sessoes.cpp`](../firmware/mestre-s3/src/servicos/comunicacao/wifi_sessoes.cpp) tenta primeiro a rede principal, administra até cinco redes secundárias salvas na NVS e exige autorização para tentativas secundárias salvo quando o modo automático foi habilitado. Trocar/restaurar rede principal ou mudar o modo automático requer `WIFI_SENHA_PERMISSAO` (com fallback para `OTA_WIFI_SENHA`). Canal preferencial, largura e potência estão em [`wifi.h`](../firmware/mestre-s3/include/nucleo/configuracao/wifi.h). Senhas privadas pertencem ao arquivo local `include/nucleo/segredos_ota.h`, criado a partir do exemplo e ignorado pelo Git.

No menu serial, a opção 5 permite testar uma rede informada, salvá-la, conectar
uma rede salva ou excluí-la. Para definir a principal, é possível informar uma
rede nova ou selecionar uma já salva; em ambos os casos o mestre testa a
conexão antes de gravar. Uma rede salva promovida deixa a lista de secundárias
e a configuração consultada pela Equipe confirma o SSID principal. A senha
pode ficar vazia para uma rede aberta;
redes protegidas exigem 8 a 63 caracteres. Antes de abrir uma sessão OTA ou
Google, o mestre procura os SSIDs autorizados e prioriza os que encontrou.
Com um único perfil autorizado, a varredura é direcionada ao SSID. Com vários,
o Mestre lê o resultado geral ponto de acesso por ponto de acesso. Se sobrar
tempo, tenta conectar pelo nome aos perfis ausentes da varredura. Se a busca
falhar, usa a ordem normal dos perfis autorizados.
Redes secundárias exigem confirmação, salvo no modo automático protegido por senha.
As credenciais e preferências ficam na NVS e não aparecem em relatórios ou logs.
`WIFI_CANAL_PREFERENCIAL` vale somente para o início da busca em modo estação:
o roteador determina o canal após a associação, e `0` aceita qualquer canal.
`WIFI_LARGURA_CANAL_MHZ` e `WIFI_POTENCIA_MAXIMA_DBM` definem os outros limites
do rádio. As funções públicas de `wifi_sessoes.h` aplicam a mesma política
quando chamadas por serviços diferentes do terminal.

[`ota.cpp`](../firmware/mestre-s3/src/servicos/manutencao/ota.cpp) verifica por padrão a cada 15 minutos um manifesto de GitHub Release por HTTPS; download exige autorização no terminal ou painel da equipe. Uma oferta sem autorização expira em 5 min e volta ao estado de cancelamento. O manifesto e cada imagem são verificados antes de aplicar. A atualização do mestre usa partições OTA e rollback; nos satélites, [`ota_satelites.cpp`](../firmware/mestre-s3/src/servicos/manutencao/ota_satelites.cpp) faz download HTTPS e envio UART confirmado em pipeline com três blocos reutilizáveis de 4 KiB. O fluxo "todos" atualiza os satélites antes do mestre. Há cancelamento e estados/progresso separados por destino. Consulte o [procedimento de release](ota.md) e os [estados públicos OTA](../firmware/mestre-s3/include/servicos/manutencao/ota.h).

Se o Wi-Fi estiver reservado por outra operação, a oferta OTA mantém o prazo original e pode ser autorizada novamente. O carro é desarmado após a abertura da sessão, antes do download. O Mestre aceita cancelamento durante a preparação da rede e até o início da seleção da partição de boot. Um cancelamento aceito durante uma espera de rede é processado quando a espera devolve o controle à OTA.

O [protocolo de comandos](../firmware/compartilhado/protocolos/protocolo_comandos.h) permite consultas e ações pelo enlace UART. [`comandos_uart.cpp`](../firmware/mestre-s3/src/servicos/comunicacao/comandos_uart.cpp) mantém o protocolo, e [`comandos_mestre.cpp`](../firmware/mestre-s3/src/servicos/comunicacao/comandos_mestre.cpp) traduz os comandos em consultas e operações dos serviços. [`enlace_uart.cpp`](../firmware/mestre-s3/src/servicos/comunicacao/enlace_uart.cpp) encaminha respostas. O satélite da equipe pode solicitar um retrato compacto e versionado do diagnóstico do mestre. Operações indisponíveis retornam uma resposta explícita.

## Terminal, apresentação e observabilidade

O [terminal serial](../firmware/mestre-s3/src/servicos/interface_local/terminal/console.cpp)
concentra a leitura da entrada, o menu principal e a navegação. Os menus maiores
ficam na mesma pasta, em módulos para Wi-Fi, sensores e operações com OTA e
satélites. Todos usam a mesma tarefa serial e as mesmas rotinas de entrada e
formatação. O menu principal apresenta estas entradas.

| Opção | Ação |
|---:|---|
| 1 | Resumo completo de diagnóstico e tarefas. |
| 11 | Estado rápido: saúde, memória, Wi-Fi, OTA, cartão SD e satélites. |
| 13 | Testa o buzzer com um tom contínuo de frequência e duração escolhidas. |
| 2 | Consultar estado OTA, verificar versão, autorizar mestre/equipe/visitantes/todos, cancelar e ajustar intervalos. |
| 3 / 4 | Configurar intervalos dos relatórios; pausar ou retomar os relatórios periódicos. |
| 5 | Gerenciar redes e política Wi-Fi. |
| 6 | Consultar satélites por ping e versão. |
| 7 | Consultar sensores, odômetro, enlace e falhas. |
| 8 | Enviar CSVs pendentes ao Google. |
| 10 | Ajustar logs por serviço, nível geral e cores do menu. |
| 0 | Redesenhar o menu. |

Em **10**, pode-se mostrar informações, apenas avisos e erros, apenas erros,
ou silenciar todos os logs serial. O perfil **avisos do NEXUS** silencia as
mensagens do ESP-IDF durante a operação e conserva avisos e erros dos serviços
e dispositivos do projeto; outro item restaura os níveis anteriores. Cada
serviço listado pode alternar seu nível individualmente. A escolha é temporária
e não apaga os registros estruturados
no cartão SD. As cores ANSI do menu podem ser desligadas se o monitor serial
não as interpretar. Senhas de redes não mostram caracteres durante a digitação;
somente a senha de permissão das ações protegidas mostra `*`.

Em **7 → 9**, o terminal permite pausar ou retomar individualmente ADC,
MPU6050, encoders, INA228, sensor interno de temperatura do ESP e OLED,
ou todos juntos. Para pausar o pedal ou os encoders, desarme a tração. A pausa
da OLED apaga a tela e suspende suas atualizações. O controle é volátil:
na próxima partida, todas as leituras voltam a ser permitidas. A pausa suspende
as chamadas de aquisição, sem desligar a alimentação dos componentes nem a
contagem física do PCNT. Enquanto os encoders estão pausados, a velocidade
publicada é zero **sem indicar que o veículo está parado**, e o percurso fica no último valor; ao retomar, as contagens
acumuladas são incorporadas ao odômetro. O MPU6050 refaz a calibração após a
retomada. Tensão/corrente/potência e dados do MPU não reaproveitam a última
amostra ao serem pausados; falhas anteriores continuam nos contadores, mas um
sensor pausado não mantém o alerta de saúde dos sensores. A temperatura interna deixa de ser
publicada como leitura válida enquanto seu sensor estiver pausado. O MPU6050
e o INA228 têm tentativas de inicialização em serviço após falha de comunicação.
Para os demais sensores, confira o log de partida após corrigir a ligação e
reiniciar. A simulação continua produzindo dados enquanto a aquisição
física estiver pausada; os controles não atuam sobre o veículo.

[`diagnostico.cpp`](../firmware/mestre-s3/src/servicos/manutencao/diagnostico.cpp) reúne contadores de sensores, UART, Wi-Fi, memória, CPU por núcleo, tarefas, menor margem de pilha e causas de saúde. [`relatorios.cpp`](../firmware/mestre-s3/src/servicos/interface_local/relatorios.cpp) controla a apresentação periódica e sob demanda. [`supervisao.cpp`](../firmware/mestre-s3/src/servicos/manutencao/supervisao.cpp) acompanha pulsos e fases; a tarefa de alta prioridade detecta a necessidade de recuperação, enquanto outra tarefa executa ações que podem bloquear. Um atraso na telemetria provoca notificação para antecipar o próximo ciclo, sem apagar a tarefa durante acesso a driver. Os canais UART podem ser recuperados individualmente.

O retrato de diagnóstico remoto solicitado pelo satélite da equipe é compacto
e versionado, com até 128 bytes de carga UART. Inclui CPU por núcleo, tarefa
de maior uso, temperatura interna, RAM/PSRAM, menor margem de pilha, causas
de saúde e contadores de falha. A saúde de memória usa amostras consecutivas
para evitar alarmes por quedas breves durante TLS e OTA; margem mínima de pilha
abaixo de 256 bytes é classificada como falha. Os limiares e prazos detalhados
estão na [arquitetura interna](arquitetura.md).

O terminal apresenta os contadores UART acumulados desde o boot para cada
satélite. Em `[UART RX]`, quadro, paridade, perda no FIFO, falha de driver e
timeout de acesso ao receptor compõem o total RX. `BREAK` e buffer cheio
aparecem à parte. `[LINK]` mostra confirmações inválidas e a idade da última
confirmação. O nível da fonte Comunicação UART controla as mensagens do
gerenciador e do parser do enlace.

### LEDs e buzzer

A [sinalização](../firmware/mestre-s3/src/servicos/interface_local/sinalizacao.cpp) atualiza os indicadores a cada 20 ms. Quando habilitado, o RGB integrado acompanha a cor e o ritmo dos LEDs externos depois de carregar os ajustes. O [OLED](../firmware/mestre-s3/src/servicos/interface_local/painel_oled.cpp), a aba **Controle** da Equipe e o log detalham a causa.

| LED externo e RGB | Buzzer | Significado |
|---|---|---|
| Amarelo piscando devagar, 600 ms aceso e 600 ms apagado | Silencioso | O Mestre está iniciando ou aguarda as condições para armar automaticamente. |
| Verde contínuo | Dois tons ascendentes, 500 Hz e 940 Hz, quando o relé arma | Operação normal. Com a atuação habilitada, indica relé energizado. |
| Amarelo contínuo | Silencioso | Há uma condição a verificar, como serviço degradado, limite em zero, armamento demorado ou prazo de armamento expirado. Depois de expirar, o rearme é manual. |
| Amarelo piscando rápido, 200 ms aceso e 200 ms apagado | Silencioso | A instalação ou validação de OTA do Mestre bloqueia a tração temporariamente. |
| Vermelho contínuo | Um tom longo de 440 Hz na entrada | A parada de emergência está ativa. |
| Vermelho piscando, 500 ms aceso e 500 ms apagado | Três bipes curtos de 620 Hz, repetidos a cada 45 s enquanto persistir | Falha crítica ou corte de tração por falha ou intertravamento. |

Os dois tons de armamento confirmam o fechamento do relé, inclusive quando outro serviço mantém o LED amarelo. Falha, parada e atualização interrompem os testes dos indicadores. A entrada no Wi-Fi, a busca de atualizações e o envio ao Google continuam disponíveis no diagnóstico, sem sinais exclusivos. O ajuste **LED integrado do Mestre** fica em **Comandos → Desenvolvedor → Mestre → Sinalização**. O ajuste de intensidade limita o PWM e aceita zero para silenciar. O buzzer é liberado após carregar esses ajustes. Se uma atualização dos LEDs falhar, a tarefa tenta novamente após 500 ms.

O teste do buzzer emite um tom de 200 a 5.000 Hz por 100 a 10.000 ms e respeita o volume configurado. O padrão é 2.000 Hz por 2.000 ms. Use a opção 13 do terminal ou o painel para escolher os valores. O teste dos LEDs acende vermelho, verde e amarelo em sequência.

Em **Comandos → Desenvolvedor → Mestre → Testes de saída**, a senha de
permissão protege os testes de buzzer, LEDs, relé e DAC. O Mestre faz a
validação antes de executar o comando. Para relé e DAC, compile o ambiente
`mestre-s3-bancada` e desconecte fisicamente o controlador de tração. Essa
variante mantém o controle normal de tração desabilitado. O teste do relé
comuta a bobina por 350 ms depois de escrever 0 V no DAC. O teste do DAC
comanda 1 V por 1,2 s com o relé aberto e volta a 0 V. Confira os contatos
e a tensão na bancada. O firmware de produção usa `mestre-s3-n16r8`.

No OLED, estados persistentes como atualização disponível retornam em janelas curtas. As páginas normais ficam visíveis entre os lembretes.

## Configuração e tarefas

Use [`include/nucleo/configuracao`](../firmware/mestre-s3/include/nucleo/configuracao)
para localizar os padrões compilados do mestre. O `main.cpp` coordena a partida e
a composição dos serviços. As credenciais locais ficam em `include/nucleo/segredos_ota.h`.
Os padrões do ESP-IDF ficam em [`sdkconfig.defaults`](../firmware/mestre-s3/sdkconfig.defaults).

| Arquivo | Ajustes principais |
|---|---|
| [`placa.h`](../firmware/mestre-s3/include/nucleo/configuracao/placa.h) | GPIOs, portas físicas, clock do microSD e capacidades de flash e PSRAM. |
| [`i2c.h`](../firmware/mestre-s3/include/nucleo/configuracao/i2c.h) | Frequência, endereços e prazos do barramento I²C. |
| [`tracao.h`](../firmware/mestre-s3/include/nucleo/configuracao/tracao.h) | Calibração do pedal e do DAC, armamento, seleção de marcha e limitador de velocidade. |
| [`odometro.h`](../firmware/mestre-s3/include/nucleo/configuracao/odometro.h) | Encoders, geometria das rodas, validade da velocidade e persistência da distância. |
| [`mpu6050.h`](../firmware/mestre-s3/include/nucleo/configuracao/mpu6050.h) | Orientação, amostragem, filtragem e recuperação do sensor de movimento. |
| [`bateria.h`](../firmware/mestre-s3/include/nucleo/configuracao/bateria.h) | Shunt do INA228, cadência de aquisição elétrica e estimativa de carga. |
| [`simulacao.h`](../firmware/mestre-s3/include/nucleo/configuracao/simulacao.h) | Fonte padrão da telemetria, dinâmica e descarga simuladas. |
| [`comunicacao.h`](../firmware/mestre-s3/include/nucleo/configuracao/comunicacao.h) | Parâmetros dos enlaces UART e cadências da telemetria. |
| [`interface.h`](../firmware/mestre-s3/include/nucleo/configuracao/interface.h) | OLED, LEDs, buzzer, terminal e intervalos padrão dos relatórios. |
| [`diagnostico.h`](../firmware/mestre-s3/include/nucleo/configuracao/diagnostico.h) | Limiares de saúde e parâmetros de supervisão. |
| [`tarefas.h`](../firmware/mestre-s3/include/nucleo/configuracao/tarefas.h) | Pilha, prioridade e afinidade das tarefas criadas pelos serviços. |
| [`wifi.h`](../firmware/mestre-s3/include/nucleo/configuracao/wifi.h) | Política e limites do Wi-Fi. |
| [`ota.h`](../firmware/mestre-s3/include/nucleo/configuracao/ota.h) | Manifesto, intervalos e limites da atualização. |
| [`historico.h`](../firmware/mestre-s3/include/nucleo/configuracao/historico.h) | Amostragem, rotação do CSV, logs e envio ao Google. |

Cada serviço inclui os arquivos dos assuntos que usa. O cabeçalho
[`veiculo.h`](../firmware/mestre-s3/include/nucleo/configuracao/veiculo.h)
agrega os assuntos do veículo para compatibilidade.

Os cabeçalhos definem os padrões do firmware. Para parâmetros editáveis, o
Mestre pode carregar valores persistidos na NVS, como calibração do pedal,
limites e perfis de marcha. Consulte os valores em uso em **Comandos →
Ajustes dos dispositivos → Mestre**.

O Mestre prioriza a PSRAM para dados de uso por tarefas, incluindo as filas de armazenamento e de mensagens da aplicação UART, o cache de respostas, o diagnóstico detalhado, os quadros do OLED, os manifestos OTA, os buffers de TLS e os caches de histórico e transferência. Wi-Fi e lwIP também preferem a PSRAM nas alocações em que o ESP-IDF permite essa escolha. O buffer de 8 KiB do fechamento do ensaio existe apenas durante a consolidação. Se essa alocação falhar, a leitura continua em blocos de 512 bytes.

As pilhas das tarefas, os controles das filas e os buffers exigidos por DMA e interrupções usam RAM interna. O diagnóstico mede separadamente o total livre e o maior bloco contíguo de cada memória. A RAM interna entra em atenção após 15 avaliações com menos de 24 KiB livres ou com maior bloco abaixo de 8 KiB.

Odômetro, aceleração, telemetria, controle do veículo, enlaces e o pipeline de OTA por UART ficam no núcleo 1. Os sensores elétricos, a tarefa principal de OTA, o registro e o upload ficam no núcleo 0. Diagnóstico, terminal, painel, relatórios, sinalização e supervisão ficam sem afinidade fixa. A [política de tarefas](../firmware/mestre-s3/include/nucleo/configuracao/tarefas.h) define essas afinidades, e o ESP-IDF também executa suas próprias tarefas nos dois núcleos.

Quando faltam recursos para iniciar o registrador do SD, a supervisão tenta criar suas tarefas novamente. O registrador então monta o cartão. Durante a publicação, a telemetria apenas encaminha amostras para a fila de gravação.

O ESP-IDF reúne em [`src/CMakeLists.txt`](../firmware/mestre-s3/src/CMakeLists.txt) o `main.cpp` e as fontes das subpastas de gerenciadores, dispositivos e serviços. O [CMake da raiz](../firmware/mestre-s3/CMakeLists.txt) usa `VERSAO_FIRMWARE` para definir a versão do projeto. O padrão é `0.1.0`.

## Limites e verificações em bancada

### Testes de falha e recuperação

Faça os testes com a tração fisicamente isolada e salve o log do mestre desde a
partida. O console primário do mestre usa 115200 baud. Use um microSD de teste
com cópia dos arquivos que queira preservar.
No menu serial, a opção `1` imprime o resumo `[TAREFAS]` e a opção `11` mostra o
estado rápido do cartão e dos satélites.

| Teste | Resultado esperado |
|---|---|
| Compare um minuto com o painel da equipe fechado e cinco a dez minutos com a aba **Mestre** aberta. Rode consultas aos dois satélites. | `enlace_equipe` e `acoes_mestre` continuam respondendo. Use 1 KiB de menor folga como meta inicial de bancada. Reinicie entre versões porque a folga exibida representa o mínimo desde o boot. |
| Ligue com um microSD FAT32 conhecido e repita a partida sem cartão. Se o soquete admitir inserção em uso, insira o cartão de teste depois da partida. | A telemetria segue ativa. A montagem é retomada na próxima janela de 30 s, mais o tempo de acesso ao cartão. O console indica a frequência usada e as amostras gravadas voltam a subir. |
| Com um cartão de teste e soquete apropriado, simule a perda do cartão e depois reconecte-o. | Após três falhas consecutivas de gravação, o registro programa a remontagem. Um upload em andamento termina antes da desmontagem. O CSV temporário é preservado para recuperação e a gravação retoma após a montagem. |
| Fora de OTA e upload, reinicie só o satélite da Equipe. Use `6 → 1` para ping da Equipe e `6 → 2` para Visitantes. | A consulta à Equipe retorna timeout enquanto o satélite estiver indisponível. Os ACKs voltam após sua partida, Visitantes segue respondendo e o tempo ativo do mestre continua avançando. |
| Compare a partida com e sem MPU6050 ou INA228 em `7 → 5` e `7 → 8`. Altere a fiação com a bancada desligada. Para testar retorno em operação, use um dispositivo de bancada apropriado para isolar alimentação e sinais. | O mestre continua ativo. O MPU6050 retenta em intervalos de 5 s e recalibra após a recuperação. Mantenha o sensor imóvel durante a calibração. O INA228 volta a publicar medições válidas quando recuperado. |
| Consulte pedal e DAC em `12 → 1`. Compare uma partida normal com uma partida com o DAC desconectado. | Com falha de escrita, o DAC passa a indisponível. Ele volta a disponível após nova sondagem e confirmação de escrita em zero. |
| Em bancada, atravesse repetidamente o limite de 30.000 contagens do PCNT enquanto consulta o odômetro e grava no SD. | Distância acumulada monotônica e velocidade sem picos nem paradas indevidas na passagem pelo limite. |
| Use pedal e gerador de pulsos de bancada para cruzar o teto de velocidade e depois baixar a velocidade, mantendo o pedal pressionado. | A referência diminui na aproximação e volta ao repouso no teto. A retomada depende das amostras novas abaixo da margem e segue a rampa da marcha quando configurada. |
| Interrompa o sinal de um encoder e depois o dos dois, em ensaios separados. | Registre as velocidades individuais, o estado do limitador e o diagnóstico. A perda simultânea pode parecer repouso no firmware atual e requer validação adicional antes da atuação física. |
| Exercite parada, rearme antecipado e rearme permitido com a tração isolada. Repita com congestionamento na rede. | O Mestre recusa pedido anterior aos 5 s mínimos, expirado na fila ou associado a condições inseguras. A parada lógica deve ser registrada separadamente de qualquer medição física de corte. |

Os CSVs novos de ensaio mostram o horário de Brasília na abertura de cada
sessão quando o Mestre tiver hora sincronizada. As amostras usam tempo em
segundos desde o início da sessão. É possível continuar um CSV antigo com
o conjunto original de colunas.

No painel da Equipe, **Desenvolvedor → Mestre → Arquivos do cartão SD** permite
apagar o conteúdo do cartão, incluindo logs, telemetria, testes e backup local.
A limpeza exige a senha de desenvolvedor e a confirmação digitada `APAGAR`.
Encerre o teste e aguarde qualquer envio ao Google antes de iniciar. A gravação
normal volta a criar arquivos depois da limpeza.

O log `gerenciador_sd` informa os GPIOs, o limite configurado e a frequência efetiva após a montagem.
O Mestre tenta operar a 2 MHz. Se a montagem falhar por erro de comunicação ou do FAT,
a próxima tentativa usa 400 kHz. Quando há falha de E/S durante a gravação e o cartão
precisa ser remontado, a recuperação também usa 400 kHz até a próxima partida.
O contador de amostras gravadas sobe quando a sincronização com o SD termina.
Se houver timeout ou CRC, confira primeiro alimentação, contato, pull-ups
e ligação SPI. Se a inicialização do cartão completar e o
log indicar falha em `f_mount`, confira o volume FAT32 num leitor e compare com
outro cartão. O firmware mantém a formatação automática desativada.

Antes de usar no veículo, confira relação e diâmetro de cada roda, orientação
do MPU6050, escala do circuito ADC, pull-ups de 3,3 V dos encoders, níveis UART,
fonte do buzzer e ligação SPI. Teste a aquisição durante upload e OTA em
ensaios separados. Compare também a disputa pela rede, remoção do cartão e
reinício após persistir o odômetro. Registre a menor folga de pilha, o maior
bloco de memória livre e os logs do SD durante TLS e atualização. Os resultados
da tabela são critérios para os ensaios.

## Controle de marcha e acelerador

A Equipe configura o limite da faixa L/M/H, a permissão de ré, a velocidade
máxima, o teto percentual do pedal e a zona morta. Também pode solicitar
parada e rearme. A tensão mínima padrão do DAC fica em `tracao.h`. O ajuste
de bancada está no terminal. Os limites de velocidade e acelerador são salvos
na NVS, e a seleção de faixa vem da chave física.

O Mestre aplica um teto progressivo à tração perto do limite e retoma
após confirmar a queda de velocidade. A retomada segue a rampa do perfil
quando configurada. Uma falha de sensor com pedal
ativo provoca parada. As saídas de tração e a leitura da chave física estão
desabilitadas na configuração atual. Consulte
[Controle de marcha e acelerador](controle-remoto.md) para ver condições de
partida, rearme, estados, contrato UART/HTTP e pendências elétricas.
