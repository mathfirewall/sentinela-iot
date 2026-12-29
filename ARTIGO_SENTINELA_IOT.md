# Sentinela IoT 2.0 — Sistema Embarcado para Cabines Inteligentes

**Versão do projeto descrita neste artigo: 2.0**

**Firmware analisado: V8.2**

## Resumo

O Sentinela IoT é um sistema embarcado de automação e segurança para cabines inteligentes. O projeto reúne acionamento local de pânico, monitoramento do estado da porta, liberação temporizada de um eletroímã Intelbras, interface web de configuração e comunicação com um serviço remoto por Wi-Fi. A arquitetura busca facilitar a instalação: ao ser ligada sem configuração, a central cria uma rede Wi-Fi própria e oferece um portal para cadastrar o dispositivo e conectá-lo à rede do local.

O firmware analisado já implementa uma base funcional de segurança e integração. A montagem real apresentada pelo autor usa uma placa de desenvolvimento ESP32 com módulo ESP-WROOM-32. A nova imagem conceitual da PCB representa essa família de módulo e os conectores previstos para a cabine. Ela serve como visualização do protótipo, enquanto a implementação elétrica final deve ser conferida no esquema e na própria placa.

![Imagem conceitual atualizada da PCB do Sentinela IoT](prototipo-atualizado.png)

## Motivação e aplicação

Uma cabine de atendimento ou serviço pode precisar de um meio rápido para solicitar ajuda, controlar o acesso e informar seu estado a uma central. A proposta concentra essas funções em um módulo conectado, que pode ser instalado junto aos dispositivos da cabine. O botão de pânico aciona uma saída de alarme, enquanto um sensor magnético informa se a porta está aberta ou fechada. A fechadura pode ser liberada por um comando autorizado ou por uma agenda de horários.

O Wi-Fi permite integrar a cabine à infraestrutura existente sem exigir uma interface de operação dedicada. Depois da configuração, o ESP32 troca eventos e comandos com uma API HTTPS. Isso permite que o sistema remoto receba notificações e solicite ações, conforme as rotas e regras definidas no servidor.

Na rede local, o firmware também anuncia o dispositivo por mDNS. O usuário pode abrir o painel usando o hostname cadastrado seguido de `.local`, por exemplo `http://cabine01.local`, sem precisar descobrir o endereço IP nem fazer uma varredura na rede. O acesso depende de o celular ou computador estar na mesma rede e oferecer suporte a mDNS.

## Configuração inicial

Quando não há dados válidos gravados, o firmware inicia um ponto de acesso com nome no formato `PANICO-SETUP-XXXX`. A senha definida atualmente no código é `Config1234`, e o endereço local do portal é `192.168.4.1`. O DNS do ponto de acesso redireciona solicitações para o portal, o que pode abrir a tela de configuração automaticamente em alguns celulares e computadores. Caso isso não aconteça, o usuário pode acessar o endereço local manualmente.

O formulário inicial permite cadastrar:

- nome do dispositivo;
- usuário e senha administrativa, com pelo menos oito caracteres;
- SSID e senha da rede Wi-Fi;
- hostname para acesso local por mDNS;
- URL base da API e token Bearer opcional.

Antes de salvar os dados, o firmware tenta conectar à rede informada por até 20 segundos. Se a conexão falhar, mantém o portal disponível e não grava as novas configurações. Após um cadastro válido, reinicia e passa a operar conectado à rede selecionada.

## Operação e funções presentes no firmware

### Botão de pânico e sirene

O botão físico de pânico está associado ao GPIO 32. Ao ser acionado, o firmware ativa a saída de sirene no GPIO 27 e registra o estado de pânico. A interface web autenticada também oferece comandos para ativar e desarmar essa saída. As mudanças podem ser enviadas à API como eventos.

### Sensor de porta

O sensor de abertura escolhido é um sensor magnético MC-38 com contato NF (normalmente fechado), ligado ao GPIO 25 com resistor interno de pull-up. O firmware interpreta nível baixo como porta aberta e nível alto como porta fechada. Como o estado elétrico esperado de um contato NF depende de como ele foi ligado ao GPIO e à referência de terra, essa correspondência deve ser validada na montagem da versão 2.0. Se a leitura ficar invertida, é necessário corrigir a ligação ou as constantes de estado no firmware. Uma filtragem de 100 ms reduz mudanças causadas por oscilações do contato. O estado aparece no endpoint local de status e pode ser publicado por MQTT no código, embora o ciclo MQTT esteja atualmente desativado na inicialização e não seja chamado pelo loop principal.

### Fechadura e agenda

O eletroímã Intelbras é comandado pelo relé da porta, ligado ao GPIO 26. Há um comando de liberação manual que mantém a saída acionada por cinco segundos. Também existe uma agenda diária com horário de abertura e fechamento, fuso UTC configurável e sincronização com o servidor. A liberação agendada depende de conexão Wi-Fi e relógio sincronizado por NTP. Se o horário não puder ser validado, o firmware não aplica a abertura programada.

O texto da interface descreve a lógica de uma fechadura eletroímã como desenergizada durante o período de abertura e alimentada fora dele. A instalação precisa confirmar se o tipo de fechadura, a lógica elétrica, os contatos do relé e o comportamento em falta de energia correspondem a essa configuração.

### Painel web e manutenção

Depois de conectado à rede, o dispositivo disponibiliza um painel local protegido por usuário e senha. Nele é possível consultar o estado, trocar a rede Wi-Fi, alterar credenciais, configurar a API, ajustar a agenda da porta, reiniciar o ESP32 e restaurar as configurações de fábrica. O painel pode ser acessado pelo hostname mDNS configurado, usando o formato `http://hostname.local`, como `http://cabine01.local`.

O botão físico de configuração está no GPIO 33. Mantê-lo pressionado por três a menos de dez segundos reinicia a placa. Mantê-lo por dez segundos ou mais executa o reset de fábrica. O reset apaga os dados principais de configuração e, no próximo início, o dispositivo volta a oferecer o portal de configuração.

### Comunicação remota

O worker HTTPS consulta periodicamente o endpoint `GET /comando?id=...` e reconhece comandos de pânico, desarme e liberação da porta. Os eventos são enviados por `POST /evento` com identificador, hostname, nome do evento e estado de pânico. A URL deve usar HTTPS, e o token configurado é enviado como Bearer. Eventos sem confirmação permanecem pendentes para nova tentativa.

O firmware ainda sincroniza a agenda com rotas específicas da API. A implementação espera que o servidor exponha os endpoints e formatos utilizados pelo código. Portanto, a integração exige um serviço compatível, além do cadastro da URL e do token.

## Como o firmware está organizado

O projeto tem dois arquivos principais. `Sentinela_IoT/Sentinela_IoT.ino` reúne a inicialização, os GPIOs, o portal de configuração, o painel web, o controle local e a comunicação HTTPS. `Sentinela_IoT/DoorScheduleSync.h` concentra a validação e a sincronização da agenda de abertura da porta.

Na inicialização, `setup()` prepara os pinos, carrega as configurações salvas e tenta conectar ao Wi-Fi. Se ainda não há configuração ou a rede salva não está disponível, `startSetupPortal()` cria o ponto de acesso e inicia a página de cadastro. Depois da conexão, o firmware inicia o servidor local e a tarefa de comunicação com a API.

O `loop()` continua atendendo o servidor web e verifica os botões e o sensor. Ele também atualiza o estado da fechadura e aplica comandos remotos recebidos pela fila. Um recorte simplificado das rotinas chamadas durante a operação mostra essa divisão:

```cpp
server.handleClient();
checkPanicButton();
monitorDoorSensor();
checkConfigButton();
updateDoor();
processRemoteCommands();
processDoorScheduleSync();
```

A comunicação HTTPS roda na tarefa `apiWorker()`, criada pelo FreeRTOS. Essa tarefa consulta comandos, envia eventos e sincroniza a agenda. As filas separam a tarefa de rede das rotinas que leem botões e controlam os GPIOs, para que as chamadas HTTPS não precisem controlar diretamente a sirene ou a fechadura.

As principais saídas e entradas usadas no firmware são:

| Função | GPIO | Implementação |
| --- | ---: | --- |
| Botão de pânico | 32 | Entrada com pull-up interno |
| Sirene | 27 | Saída de acionamento do relé |
| Eletroímã da porta | 26 | Saída de acionamento do relé |
| Sensor MC-38 NF | 25 | Entrada com pull-up interno |
| Botão de configuração e reset prolongado | 33 | Entrada com pull-up interno |

## Componentes representados na imagem conceitual atualizada

A imagem `prototipo-atualizado.png` apresenta uma proposta visual de PCB com os seguintes itens identificáveis:

- entrada identificada como 12 V CC e fusível F1 marcado como 5 A;
- placa de desenvolvimento com módulo ESP32;
- três relés Songle SRA-05VDC-AL com contatos NO, COM e NC;
- saídas identificadas para sirene 12 V, eletroímã 12 V e saída geral 12 V;
- bornes para sensor magnético NF e botão de pânico;
- indicadores de alimentação, Wi-Fi e status, além de botões identificados como configuração e reset.

Esses dados descrevem os rótulos visíveis na ilustração. A imagem não substitui o esquema elétrico nem confirma valores de componentes, conexões, trilhas, isolamento ou capacidade real dos relés e bornes. A arte mantém a identidade visual ZaraByte Security IoT v2.0, e o nome do sistema embarcado descrito neste artigo é Sentinela IoT 2.0.

## Compatibilidade entre a imagem conceitual e o firmware

O firmware e a montagem real usam ESP32 DevKit com ESP-WROOM-32, e o código atribui funções aos GPIOs 32, 33, 27, 26 e 25. A nova imagem agora mostra um módulo ESP32, coerente com a plataforma usada. O firmware controla duas saídas de relé, uma para sirene e outra para a fechadura. A terceira saída, identificada na imagem como saída geral, ainda não tem controle associado no firmware. O desenho é uma referência visual e não um esquema de fabricação validado.

O controle de luminárias e do ar-condicionado faz parte da ideia da cabine, mas não foi encontrado no firmware analisado. Não há rotinas, interfaces ou saídas identificadas para esses equipamentos. Para incluir essas funções, será necessário definir os atuadores e sensores, acrescentar os controles ao código e compatibilizar o hardware com o microcontrolador escolhido.

## Segurança e próximos passos de engenharia

O portal de configuração usa atualmente uma senha de ponto de acesso fixa (`Config1234`). Para implantação real, recomenda-se substituir esse padrão por uma credencial única por unidade ou por um método seguro de provisionamento. O firmware também calcula o hash da senha administrativa com SHA-1, que deve ser substituído por uma função de derivação de senha mais robusta antes de uma implantação que exija proteção reforçada. A API usa HTTPS com uma âncora de certificado embutida, e o próprio código alerta que a validação de certificado precisa ser verificada para o ambiente de produção.

A imagem inclui saídas e alimentação de 12 V, mas o circuito final deve ser revisado para a corrente dos atuadores, proteção contra transientes, dimensionamento térmico, isolamento e estado seguro durante energização ou falha. Fechaduras, sirenes e qualquer carga ligada à rede elétrica devem ser tratados conforme as especificações dos fabricantes e as normas aplicáveis. Um teste em bancada deve validar cada GPIO, polaridade, reset, perda de Wi-Fi, perda de energia e comportamento do relé antes da instalação em uma cabine ocupada.

## Conclusão

A versão 2.0 do Sentinela IoT oferece uma base para segurança conectada em cabines: configuração por portal Wi-Fi, botão de pânico, sirene, monitoramento da porta, controle temporário e agendado da fechadura, interface local e integração HTTPS. A montagem real usa ESP32 DevKit com ESP-WROOM-32, e a imagem conceitual representa essa plataforma. Para completar a proposta da cabine inteligente, ainda será necessário implementar o controle de iluminação e ar-condicionado e definir no firmware o uso da terceira saída mostrada na imagem.
