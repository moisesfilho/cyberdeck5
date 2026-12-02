# Wi-Fi shell flows

`wifi search` scans and presents one entry per SSID, ordered by strongest RSSI.
Use Up/Down to navigate, Enter to select, and Escape to cancel. Open networks
connect immediately; saved credentials are reused, while a new protected
network asks for a password displayed only as asterisks. A configuration is
persisted only after the station reports both association and an IP address.
Attempts expire after 15 seconds and late scan/connection callbacks are ignored
by generation tokens.

## Event dispatch and persistence

The `GOT_IP` callback performs no heavy work in `sys_evt`. It publishes an event
snapshot to the Wi-Fi dispatch, and a dedicated coordinator worker serializes
network-side effects and persistence. This keeps blocking I/O, long mutex
holds, and retries out of both the system event task and the LVGL thread.

Ownership is transferred explicitly when an asynchronous operation is queued.
The dispatch/coordinator acknowledges or releases each item, including queue
overflow and retry paths. Connection, scan, and persistence tokens identify the
current generation, so stale callbacks from cancelled, timed-out, or superseded
attempts are ignored.

Scanning is asynchronous. Its callback copies the result snapshot before the
UI-side flow deduplicates and orders SSIDs. Cancellation and timeout invalidate
the generation. Credentials are persisted only after `connected` and `has_ip`;
failure paths roll back transient state. The forget flow performs an explicit
wipe of the persisted credential and never displays or logs the password.

This dispatch/coordinator boundary fixes the reboot observed immediately after
`GOT_IP`, which was caused by heavy work running in `sys_evt`.

`wifi saved` lists saved SSIDs without exposing credentials. Use Up/Down to
navigate, Enter to request forgetting the selected network, and Escape to exit.
Forgetting requires a second Enter to confirm; Escape cancels the confirmation.

## Auditoria da rede conectada

`wifi audit` captura somente a associação atual da interface local. A UI
mostra diretamente o status e os campos `ssid`, `bssid` e `ip`; campos
indisponíveis aparecem como `<missing>`. O comando padrão não executa
persistência.

Use `wifi audit save` como único fluxo explícito de persistência. O caminho
de comando cria o diretório `/sdcard/wifi-audit/` no worker e escolhe o nome
`wifi-audit-YYYYMMDD-HHMMSS.txt` usando o relógio GMT-3 já usado no header.
O arquivo não substitui um destino existente. Os sidecars `.tmp` e `.bak`
permanecem no mesmo diretório; o caminho final só é mostrado depois do ACK de
uma publicação durável real. A grafia legada é rejeitada.

O arquivo usa seis linhas `key=value`, na ordem `version`, `token`, `status`,
`ssid`, `bssid` e `ip`. Valores são limitados e sanitizados, e a transaction
mantém a ordem `write` -> `fsync` -> `close` -> `rename` antes do ACK. Toda a
persistência usa o seam `cyberdeck_wifi_audit_persistence`; o worker da
auditoria e a task `wifi_audit_io` permanecem fora da thread LVGL. No ESP/FatFs,
a task possui deadline bounded de 2 s e uma operação VFS bloqueada fica
quarentenada, sem liberar uma segunda transação concorrente.

A recuperação de sidecars é fail-closed: um `.bak` só é restaurado quando
necessário, artefatos stale são removidos apenas com destino comprovadamente
preservado e, se o rollback falhar, `.tmp` e `.bak` são mantidos para
recuperação. Não há ACK de sucesso sem publicação. O guard single-shot é
liberado somente no drain do resultado (inclusive falha), rejeição da fila ou
teardown, e tokens monotônicos descartam trabalho obsoleto.

## Levantamento passivo de redes próximas

`wifi survey` inicia uma única sessão em RAM (30 s por padrão). Configure a
duração antes da sessão com `wifi survey duration <10-120>`; a escolha não é
persistida. O primeiro scan é imediato. Os seguintes são sequenciais, com
intervalo efetivo `max(5 s, ceil(duração/6))`, e no máximo seis scans. Assim,
uma sessão padrão amostra em 0/5/10/15/20/25 s; o limite de intervalo de 5 s
também distribui até seis amostras em sessões longas. `wifi survey cancel`
invalida a sessão; callbacks/resultados tardios são descartados. Uma sessão
ativa recusa outra sessão e bloqueia `wifi search` até terminar/cancelar.

Cada scan é explicitamente passivo (sem probes) via `wifi_mgr_scan_passive`,
mantendo o limite existente de 16 registros por scan. A sessão agrega até 32
redes únicas por BSSID, mantém as 32 mais fortes observadas, ordena por RSSI
decrescente e desempata por BSSID. BSSID ausente usa SSID+canal como chave; SSID
oculto, BSSID/canal/segurança desconhecidos aparecem explicitamente. Segurança
usa os valores `wifi_auth_mode_t` do ESP-IDF 5.5; valores futuros/desconhecidos
são apresentados como `unknown`. Tendências count/min/avg/max são calculadas em
RAM por rede somente para a sessão; `avg` é média inteira truncada em direção a
zero. Nada é retido entre boots.

O scan pode degradar temporariamente o link Wi-Fi existente, inclusive uma
sessão SSH; o comando avisa antes de iniciar. Não associa, envia payload nem
inicia probes dirigidos. O cancelamento não desconecta a rede.

`wifi survey export` prepara uma confirmação separada, válida por 30 s;
`wifi survey export confirm` grava em `/sdcard/wifi-survey/`. SSID e BSSID são
mascarados por padrão. Para exportar identificadores, use
`wifi survey export unmasked` e confirme com
`wifi survey export confirm unmasked`; o segundo comando explicita a exposição.
O arquivo versionado é limitado a 8192 bytes, contém a sessão e estatísticas,
e usa nome timestamp GMT-3 sem substituir um destino existente. A política
enum `survey` do seam `cyberdeck_wifi_audit_persistence` aceita exclusivamente
esse diretório/nome; ambas as políticas compartilham validação confinada,
transação, lease/fence WRITE, sidecars temporários/backup e rollback FatFS. O
contrato não promete atomicidade POSIX. Falha de write/fsync/close/rename ou
rollback nunca é reportada como exportação bem-sucedida.

## Limitação declarada do deadline do stop (W-runner, B5)

`wifi_mgr_stop` delega a orquestração ao `cyberdeck_wifi_runner` (portas ESP
estreitas e tipadas; `cyberdeck_wifi_lifecycle` continua a única máquina de
fases). O contrato de `stopped` é exatamente:

O deadline do stop limita apenas as esperas controladas pelo runner/adapters
(lock de scan, quiesce de listeners, quiesce/join dos workers, wipe com mutex e
delete de timers). Ele NAO limita a execucao de `esp_wifi_stop`,
`esp_wifi_deinit`, `esp_netif_destroy`, `esp_event_loop_delete_default` nem o
chaveamento de energia do radio, porque essas APIs nao expoem timeout nem ACK
verificavel. Portanto `stopped` significa: todas as esperas do runner concluidas
dentro do orcamento E todas as chamadas de teardown retornaram
`confirmed`/`benign_absent`; nao e prova end-to-end de que driver/netif/event loop
terminaram em tempo limitado.

Consequência operacional: um `ESP_ERR_TIMEOUT`/`ESP_ERR_INVALID_STATE` no stop
retém jobs, fila, mutex e handles para retry — nunca publica `stopped` com
teardown incerto. As chamadas de teardown usam uma allowlist explícita de erros
benignos (`ESP_ERR_WIFI_NOT_STARTED`, `ESP_ERR_WIFI_NOT_INIT`,
`ESP_ERR_NOT_FOUND` no unregister e `ESP_ERR_INVALID_STATE` no event loop) e
qualquer outro código falha fechado.

## Start/rollback do manager Wi-Fi (W-runner, slice 2)

`wifi_mgr_start` delega a orquestração de criação e rollback ao
`cyberdeck_wifi_start_runner`, compartilhando o vocabulário de portas e a única
máquina de fases `cyberdeck_wifi_lifecycle` com o stop. O orçamento total é
10.000 ms, derivado de `cyberdeck_wifi_runner::k_max_budget_ms`; o rollback de
uma falha consome o saldo da mesma operação. A espera controlada de 500 ms para
estabilização do rail, joins, wipe com mutex e remoção de timers usam o saldo
restante. Sem saldo ou confirmação, o start falha fechado e retém os recursos
em quarentena para retry explícito por `wifi_mgr_stop`; não há retry automático
nem reboot. Falha de `xQueueReset` aborta antes de reabrir a admissão, publicar
estado ou retornar sucesso.

Limitação B5 análoga: o orçamento cobre somente esperas controladas pelo runner
e adapters. Não limita nem comprova ACK end-to-end de
`esp_hosted_init/connect_to_slave`, `esp_wifi_init/start/stop/deinit`,
`esp_netif_destroy`, `esp_event_loop_delete_default` ou chaveamento de energia.
`started` significa que a sequência controlada terminou, a fila foi resetada,
a admissão foi reaberta e o snapshot coalescido foi publicado; rollback
`stopped` significa que as etapas observáveis de teardown foram confirmadas.
Nenhum dos estados prova prazo global do hardware/driver.
