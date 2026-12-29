# Sentinela IoT 2.0

Central embarcada para segurança e controle de acesso em uma cabine inteligente. O protótipo usa ESP32 DevKit com ESP-WROOM-32 e firmware baseado em Arduino. O dispositivo monitora um botão de pânico e um sensor magnético, aciona a sirene, controla a liberação do eletroímã da porta e se integra a uma API HTTPS.

**Projeto 2.0 · Firmware V8.2**

> **Estado do projeto:** versão 2.0 em protótipo. A imagem abaixo é uma representação conceitual da placa e não substitui o esquema elétrico nem os arquivos de fabricação.

![Imagem conceitual atualizada da placa Sentinela IoT](prototipo-atualizado.png)

## Recursos

- Portal de configuração Wi-Fi quando o dispositivo ainda não foi configurado ou não encontra a rede salva.
- Painel local autenticado para status, configurações, agenda e comandos.
- Acesso pelo hostname mDNS, no formato `http://cabine01.local`.
- Botão físico de pânico com acionamento da saída de sirene.
- Sensor magnético MC-38 NF para indicar abertura e fechamento da porta.
- Liberação manual da fechadura por cinco segundos.
- Agenda diária de liberação, sincronizada com uma API e dependente de horário NTP válido.
- Envio de eventos e consulta de comandos remotos por HTTPS.
- Reset físico por botão de configuração.

O firmware atual controla duas saídas de relé, para sirene e eletroímã. A terceira saída, indicada como “Saída Geral” na imagem, ainda não tem função implementada no código. O controle de iluminação e ar-condicionado também não faz parte desta versão.

## Hardware e pinagem

| Sinal | GPIO ESP32 | Observação |
| --- | ---: | --- |
| Relé da sirene | 27 | Ativo em nível alto no firmware |
| Botão de pânico | 32 | Entrada com pull-up interno, botão para GND |
| Sensor MC-38 NF | 25 | Entrada com pull-up interno |
| Relé do eletroímã da porta | 26 | Ativo em nível baixo no firmware |
| Botão de configuração/reset | 33 | Entrada com pull-up interno |
| LED de Wi-Fi | 2 | A lógica depende do LED integrado da placa usada |

O firmware interpreta GPIO 25 em nível baixo como porta aberta e em nível alto como porta fechada. Confirme essa leitura com o MC-38 NF instalado, pois a lógica observada depende da ligação do contato. Se ficar invertida, ajuste a fiação ou `DOOR_SENSOR_OPEN` e `DOOR_SENSOR_CLOSED` no sketch.

Não conecte sirene, eletroímã ou outra carga diretamente aos GPIOs. Use acionadores e relés adequados à tensão e corrente das cargas. Confirme a polaridade do circuito da fechadura, os contatos NO/COM/NC e o estado seguro durante energização e falta de energia antes de instalar.

## Requisitos de desenvolvimento

- Arduino IDE 2.x ou ambiente Arduino compatível.
- Placa ESP32 DevKit com ESP-WROOM-32.
- Core Arduino-ESP32 instalado no Arduino IDE.
- Biblioteca `PubSubClient`, incluída no código. O MQTT está desativado no fluxo principal atual, mas o cabeçalho continua sendo necessário para compilar.
- Suporte a `cJSON` fornecido pelo ambiente ESP32 usado para compilar `DoorScheduleSync.h`.

O sketch está em `Sentinela_IoT/Sentinela_IoT.ino`. O arquivo `DoorScheduleSync.h` fica na mesma pasta porque é incluído pelo sketch.

### Compilar e gravar

1. Instale o core ESP32 pelo Boards Manager do Arduino IDE.
2. Instale `PubSubClient` pelo Library Manager.
3. Abra a pasta `Sentinela_IoT` ou o arquivo `Sentinela_IoT.ino` no Arduino IDE.
4. Selecione a placa ESP32 Dev Module ou o perfil correspondente à sua ESP32 DevKit.
5. Selecione a porta serial, compile e grave o firmware.
6. Abra o Monitor Serial em 115200 baud para acompanhar a inicialização.

O perfil exato de placa e opções de gravação podem variar entre placas ESP32 DevKit. Não publique credenciais Wi-Fi, tokens de API ou senhas administrativas no repositório.

## Primeira configuração

Sem configuração válida na EEPROM, o ESP32 cria uma rede de provisionamento com nome no formato `PANICO-SETUP-XXXX` e senha atualmente fixa `Config1234`. Conecte-se a essa rede e abra `http://192.168.4.1`. O redirecionamento do portal pode abrir automaticamente em alguns dispositivos. Se não abrir, digite o endereço no navegador.

O portal solicita nome do dispositivo, hostname, usuário e senha administrativa, rede Wi-Fi e credenciais da API. A senha administrativa precisa ter pelo menos oito caracteres. O firmware testa a conexão Wi-Fi antes de gravar a configuração e reinicia depois de salvá-la.

Depois de entrar na rede local, abra o endereço configurado, por exemplo `http://cabine01.local`. O hostname mDNS deve ser único na rede. Se o cliente não resolver `.local`, acesse o IP local informado pelo roteador ou pelo Monitor Serial.

**Atenção:** a senha do ponto de acesso de configuração é fixa no firmware. Troque-a antes de uma implantação pública ou comercial. O hash da senha administrativa também usa SHA-1 nesta versão.

## Operação dos botões

- Um acionamento do botão de pânico ativa a saída da sirene. O desarme pode ser feito no painel local ou por comando remoto autorizado.
- O botão de configuração no GPIO 33, pressionado de 3 a menos de 10 segundos, reinicia o ESP32.
- Mantê-lo pressionado por 10 segundos ou mais executa o reset de fábrica. O equipamento reinicia sem a configuração de rede e abre novamente o portal.

## Integração com a API HTTPS

Cadastre a **URL base** da API no portal, sem adicionar `/comando`, `/evento` ou as rotas da agenda. O firmware exige `https://`, valida o certificado com a CA embutida e precisa sincronizar o relógio via NTP. Se houver token, ele é enviado em `Authorization: Bearer <token>`.

### Consulta de comandos

A cada aproximadamente três segundos, o ESP32 chama:

```http
GET /comando?id=PANICO-XXXXXX
Authorization: Bearer <token>
```

A API responde com texto simples. `none` significa que não há ação pendente. Os valores reconhecidos são:

```text
panic
disarm
door
open
open_door
```

`panic` ativa a sirene, `disarm` desativa a sirene e `door`, `open` ou `open_door` liberam a porta por cinco segundos.

### Eventos enviados pelo dispositivo

O ESP32 envia eventos por `POST /evento`, com `Content-Type: application/json`:

```json
{
  "id": "PANICO-XXXXXX",
  "hostname": "cabine01",
  "evento": "door_open",
  "panic": false
}
```

Os nomes de evento incluem `panic`, `disarm`, `door_open`, `door_closed` e `door_release`. Eventos sem resposta HTTP de sucesso permanecem pendentes para nova tentativa.

### Sincronização da agenda

A API deve implementar estas rotas adicionais:

`GET /door-schedule?id=PANICO-XXXXXX` retorna uma revisão e o horário desejado:

```json
{
  "revision": 1,
  "schedule": {
    "enabled": true,
    "opensAt": "07:00",
    "closesAt": "22:00",
    "utcOffset": -4
  }
}
```

Quando o usuário altera a agenda no painel local, o ESP32 envia `POST /door-schedule/local` com `id`, `expectedRevision` e `schedule`. A API deve responder com HTTP 200 e JSON contendo `revision`. Se a revisão esperada estiver desatualizada, HTTP 409 faz o dispositivo buscar a configuração vigente na central.

O dispositivo também envia `POST /door-schedule` com `id`, `revision`, `clockSynced` e `schedule` para informar o estado aplicado localmente. Os horários são strings `HH:MM` e `utcOffset` é um deslocamento inteiro de UTC entre -12 e +14.

## Arquitetura do firmware

`setup()` configura GPIOs e memória persistente, carrega a configuração e inicia o portal ou o modo normal. `loop()` atende as requisições locais, lê os botões e o sensor, atualiza a fechadura e processa comandos recebidos. `apiWorker()` roda em uma tarefa FreeRTOS separada para consultar a API e enviar eventos. `DoorScheduleSync.h` trata a sincronização e validação da agenda.

## Limitações conhecidas

- A imagem da PCB é conceitual e não constitui documentação de fabricação.
- A imagem mostra três relés. O firmware usa dois, para sirene e porta. A saída geral não foi implementada.
- Iluminação e ar-condicionado ainda não têm controle no firmware.
- A lógica do MC-38 NF deve ser verificada na montagem real.
- O portal de configuração usa senha fixa `Config1234`.
- O ciclo MQTT está desativado na operação atual, apesar da dependência `PubSubClient` permanecer no sketch.
- A imagem mantém a identidade visual ZaraByte Security IoT v2.0. O nome do sistema embarcado neste repositório é Sentinela IoT 2.0.

## Arquivos principais

```text
.
├── Sentinela_IoT/
│   ├── Sentinela_IoT.ino
│   └── DoorScheduleSync.h
├── prototipo-atualizado.png
├── ARTIGO_SENTINELA_IOT.md
└── README.md
```

O artigo descritivo do projeto está em `ARTIGO_SENTINELA_IOT.md` e pode ser publicado separadamente no Medium.
