# coletor-ativos-p4

Inventário de rede que se atualiza sozinho. Um coletor descobre o que está ligado na rede e publica por MQTT; um servidor pequeno guarda o histórico e mostra um painel ao vivo.

O coletor foi escrito para a placa Guition JC-ESP32P4-M3-DEV (ESP32-P4 com Ethernet). Há também um sensor em Linux no mesmo formato, para usar o sistema sem a placa.

![Painel ao vivo](docs/painel.png)

Artigo sobre o projeto: [O que está ligado na sua rede agora?](https://www.linkedin.com/pulse/o-que-est%C3%A1-ligado-na-sua-rede-agora-uma-placa-de-pode-mattos-nhnof/)

## Estado

| Parte | Situação |
|---|---|
| Servidor, banco e painel | Em uso |
| Sensor em Linux | Em uso; é a origem dos dados da imagem |
| Firmware do ESP32-P4 | 0.2.2 em teste na placa desde 15/12/2026; compila no ESP-IDF 6.1.1 |
| Atualização pela rede (OTA) | Testada na placa, inclusive a volta automática à versão anterior quando a nova não obtém IP |
| Leitura de PROFINET | Escrita, não testada com equipamento real |
| Registro em microSD | A fazer |

## O que o coletor faz

- Escuta a rede em modo promíscuo e registra cada MAC de origem, com protocolo e volume.
- Pergunta por ARP em toda a sub-rede a cada 60 segundos.
- Envia PROFINET DCP Identify-All e lê nome de estação.
- Publica em `coletor/<id>/{status,trafego,ativos,novo}` e aceita o comando `varrer` em `coletor/<id>/cmd`.
- Aceita firmware novo pela rede (`POST /ota` com o cabeçalho `X-Token`) e volta à versão anterior se a nova não obtiver IP.

```
[coletor: ESP32-P4 ou Linux] --MQTT--> [Mosquitto] --> [servidor.py + SQLite] --> [painel]
```

## Instalar o servidor

Precisa de um Debian 13 acessível por SSH como root. Pode ser um contêiner com 512 MB de memória. Na máquina de onde você instala, é preciso ter a lista de fabricantes do nmap (pacote `nmap-common` no Debian).

```sh
cd servidor
MQTT_USER=coletor MQTT_PASS='uma-senha-sua' ./instala.sh root@192.0.2.10
```

O painel abre em `http://192.0.2.10`. Para ter dados sem a placa, ligue o sensor em Linux no próprio servidor. Ele usa a interface `eth0`; se a sua tiver outro nome, mude `IFACE` no arquivo `coletor-sensor.service`.

```sh
ssh root@192.0.2.10 systemctl enable --now coletor-sensor
```

Para dar nomes aos aparelhos, crie `/var/lib/coletor/nomes.tsv` com uma linha por aparelho: MAC em minúsculas, tabulação, nome.

## Compilar o firmware

Com o ESP-IDF 6.1 ativo:

```sh
cd firmware
cp sdkconfig.local.exemplo sdkconfig.local   # preencha broker e senha
idf.py -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.local" build
idf.py -p /dev/ttyUSB0 flash monitor
```

Os pinos do PHY (MDC 31, MDIO 52, RST 51) são os da Guition. Para outra placa, mude em `idf.py menuconfig`, no menu "Coletor de ativos". A configuração padrão é para chips ESP32-P4 anteriores à revisão 3.

## Segurança

- O painel não tem login e mostra nomes, IPs e MACs. Deixe-o só na rede interna.
- O MQTT tem usuário e senha, mas não usa TLS.
- Use apenas em redes suas ou com autorização. A varredura envia quadros para todos os endereços da faixa.

## Limites

Num switch comum, o coletor vê broadcast, multicast e o tráfego dele mesmo, não a conversa entre outros aparelhos. Isso basta para saber quem está na rede. Para medir todo o tráfego, é preciso espelhar uma porta do switch. Celulares que trocam de MAC podem aparecer mais de uma vez.

## Pastas

- `firmware/`: coletor para ESP32-P4
- `servidor/`: broker, banco, painel e sensor em Linux
- `case/`: caixa para impressão 3D (OpenSCAD e STL)

## Licença

MIT
