# cyberdeck5 Code Map

## Ordem de validacao e revisao

Para mudancas dependentes do hardware, concluir testes focados e validação no
Tab5 antes de solicitar a revisão final ampla, se o dispositivo estiver disponível
e o cenário for seguro/autorizado. Se não for possível, registrar o bloqueio e
manter `manual_validation: pending`; os gates host/build não demonstram
comportamento físico. O roteiro do player está em
`tests/manual/music-player-validation.pt-BR.md`; a sequência e as exceções seguem
`agent-toolkit/workflows/developer-workflow.md`.

## Validacao de firmware

Como o projeto produz firmware para um dispositivo específico, implementações
devem ser validadas no dispositivo de teste conectado, com flash do firmware
compilado quando disponível. Consulte `AGENTS.md` para o procedimento Serial-JTAG
e registre a validação física como pendente quando o dispositivo não estiver
disponível.

## Captura LVGL compartilhada

`components/cyberdeck/include/platform/display/cyberdeck_lvgl_dispatch.h` e
`src/platform/display/cyberdeck_lvgl_dispatch.cpp` expõem `run(fn, ctx,
timeout_ms)`: serializam callers com deadline, adquirem/liberam o display lock
antes da espera, e usam a máquina atômica host-testável
`cyberdeck_lvgl_dispatch_state.{h,cpp}`. `Job::status` é uma única palavra
atômica com o `State` nos 3 bits baixos e o token nos demais, então o claim do
callback (`start`) compara estado+token num só CAS e um callback stale nunca
reivindica um slot cancelado e rearmado. `Payload{fn, ctx}` é copiado para o
`Job` por `queue()` antes do CAS de release e só é lido por
`claimed_payload()` depois do claim bem-sucedido; não existe mais estado
compartilhado de callback lido fora desse caminho. Timeout cancela somente
trabalho ainda QUEUED; trabalho RUNNING é detachado e a liberação da admissão
tem um único dono por transição: `cancel`/`finish` em RUNNING → chamador,
detach (`running`→`detached`) e `finish` em DETACHED → callback, e um detach
repetido em slot DETACHED também responde callback (o primeiro detach já
transferiu a liberação; devolver chamador liberaria a admissão duas vezes).
`cyberdeck_lvgl_dispatch_state.cpp` fixa com `static_assert` que o `State` ocupa
exatamente os 3 bits de `k_state_bits` (`idle` == 0, `cancelled` == máscara), e
`run()` documenta que não pode ser chamado da própria task LVGL: o callback só
roda nessa task, então o chamador esperaria o budget inteiro, detacharia e
retornaria false. O contexto
precisa permanecer válido até conclusão do callback, inclusive após timeout.
Latência máxima de uma chamada: display lock 1000 ms + budget compartilhado de
`timeout_ms` (admissão + conclusão) + `k_detach_grace_ms` (250 ms), ou seja
3250 ms com `timeout_ms` 2000. `test_lvgl_dispatch_state` cobre
cancelamento/rearm com callback antigo tardio, detach com liberação única,
callback duplicado/fora de ordem e timeout RUNNING com rearm rejeitado; também
fixa (TEST-LVGL-DISPATCH-06) que um slot CANCELADO sem rearm rejeita o callback
stale que chega com o token antigo correspondente, (07) que um segundo detach em
slot DETACHED mantém a liberação com o callback e (08) o truncamento consistente
do token nos 29 bits em `queue`/`start`. Os consumers Serial-JTAG (`cyberdeck_serial_bridge.cpp`) e HTTP
(`cyberdeck_display_port.cpp`) executam snapshot somente em callback LVGL e
reutilizam draw buffers persistentes; HTTP copia o frame para memória própria
apenas após sucesso. Ambos zeram
`s_snapshot_result`/`s_snapshot_error`/`s_snapshot_width`/`s_snapshot_height`
antes de `run()`; uma escrita atrasada de callback detachado anterior é
corrida benigna documentada no código, porque a admissão só é rearmada depois
do `finish` desse callback, logo o callback novo é o último escritor do valor
observado. `test_display_lock_contract.py` protege despacho, lifetime,
erros/cleanup e stacks 16384/6144 (`serial_brg`/screenshot; ver a nota de
recovery do `serial_brg` abaixo); o teste comportamental de BMP Serial continua
em `test_serial_screen_dump.cpp`. O contrato também fixa o formato do callback
compartilhado (TEST-DISPLAY-LOCK-06..08): `start` antes de `claimed_payload`, um
claim que falha retorna antes de `finish`/liberação, uma única liberação
condicionada a `AdmissionOwner::callback`, ausência de payload em globais e o
budget documentado (1000 + timeout + 250 = 3250 ms).

## Testes host

`tests/host/keymap/Makefile` mantém os alvos focados e o agregado `test`.
`BINS` representa artefatos de build; `test-build` constrói essa lista e então
`test` executa os cenários/gates ordenadamente. Exceção: `test_event_log_shim`
compila e executa seu binário na própria receita de build. Use
`make -C tests/host/keymap <alvo>` para
execução focada; para paralelizar somente a construção do agregado, passe
`-jN` ao make (por exemplo, `make -C tests/host/keymap -j4 test`). Sem essa
opção, a construção é serial. O Makefile não sobrescreve jobserver/jobs do
chamador. Os cenários e gates continuam ordenados. A CI exige gcovr mínimo de
80% de linhas, 90% de funções e 50% de branches, além do scope guard de TUs;
alvos focados não executam esses gates globais. Executáveis `<alvo>_bin` ficam
na raiz de `tests/host/keymap/`. Alvos incrementais por TU armazenam objetos,
depfiles `.o.d` e sidecars gcov em diretórios `test_<alvo>/`; alvos monolíticos
não têm diretório por alvo e gravam sidecars gcov na raiz com nomes como
`<alvo>_bin-<tu>.gcda`. Para coverage, não execute instâncias concorrentes no
mesmo diretório; `clean` remove executáveis listados em `BINS`, nomes legados
listados em `LEGACY_TEST_ARTIFACTS`, diretórios de objetos/depfiles e sidecars
gcov da raiz (`*.gcda`, `*.gcno`, `*.gcov`). Deve ocorrer fora de uma execução.
Consulte `AGENTS.md` para os comandos operacionais detalhados.

Os oito alvos `test_save_sidecar_recovery`,
`test_wifi_survey_export_controller`, `test_netdiag_controller`,
`test_netdiag_tcp_adapter`, `test_event_log_runtime`,
`test_sd_io_coordinator`, `test_battery_contract` e `test_battery_view` usam
objetos/depfiles incrementais em diretórios isolados por alvo, com depfiles
`.o.d` e regra vazia explícita para evitar que Make tente construir `.d.o`.
Seus binários `_bin` pertencem a `BINS`; `test-build` compila artefatos, sem
executar cenários nesses alvos (exceto a receita histórica de `test_event_log_shim`,
que compila e executa no build). Os binários dependem dos objetos incrementais, das fontes
e do `Makefile`, para mudanças transitivas de headers e receitas/flags propagarem
até relink. Os wrappers `.PHONY` focados sempre executam o(s) cenário(s)
após garantir o binário atual. Os cenários estão no agregado uma única vez e
mantêm a ordem existente; `test_event_log_runtime` permanece após os quatro
cenários inicialmente migrados. Objetos dependem explicitamente do `Makefile`
para invalidar quando flags/receitas mudam. `clean` remove novos e antigos
binários, diretórios de objetos/depfiles e gcov correspondente.

Os alvos puros `test_ble_types`, `test_ble_state_machine`,
`test_ble_event_dispatch`, `test_ble_store` e `test_ble_command_parse` também
usam artefatos `_bin` e objetos/depfiles incrementais isolados por alvo. Os
includes e flags originais são preservados (`-Icontracts`, `-Ishim` quando
aplicável); `test-build` compila esses artefatos, enquanto wrappers `.PHONY` focados
sempre executam o binário atual. No agregado, os cinco cenários mantêm sua ordem
e executam uma vez cada. `clean` remove binários legados e diretórios de objetos/
  depfiles; o padrão existente de `.gitignore` cobre esses artefatos.

Os alvos incrementais por TU estão declarados no `Makefile`: objetos próprios
por alvo, depfiles `.o.d` em `MAKE_DEPFILES`, artefatos `_bin` em `BINS`, wrappers
`.PHONY` para executar cenários e limpeza dos diretórios. A ordem de TUs/link,
flags e includes originais é preservada. O contrato estrutural fixa a lista
dos alvos cobertos e verifica seus objetos, flags e dependências. Os pilotos
`test_screen_protection` e `test_wifi_audit` também têm contratos próprios,
`test_screen_protection_contract.py` e `test_wifi_audit_contract.py`, que cobrem
suas respectivas migrações.

`tests/host/keymap/test_incremental_batch_contract.py` cobre 30 alvos: os onze
alvos migrados anteriormente, os seis Tier-A de Wi-Fi event dispatch,
persistence queue/coordination, clock formatter, terminal filter e edit line,
os três alvos de indicador Wi-Fi, layout do ícone e menu, e os quatro alvos de
histórico, evento do teclado, log recente e máquina de estados Wi-Fi, além do
coordenador de rede, compositor de linhas SSH, mapa de teclas,
BMP e orientação. Verifica paridade
de TUs/flags contra o Makefile baseline,
dependências diretas/transitivas, controle negativo e mutações. O alvo
`test_incremental_batch_contract` executa esse contrato uma vez no agregado;
ele não é artefato de `BINS`.

`test_storage_facade.cpp` usa um app host com estado de execução explícito:
`start()` marca running e `stop()` limpa o estado, permitindo que o runtime
valide corretamente o ciclo de parada e a revogação do grant.
Os testes `test_app_runtime.cpp` e `test_shell_app.cpp` cobrem start repetido
do foreground ativo, inclusive a preservação do console. Ao ativar outro
foreground, o runtime preserva o owner do console e seus dependentes, evitando
invalidar a sessão que está executando o comando; stop/restart explícitos e
stop-all protegem as cascatas do owner; stop-all ainda tenta parar aplicativos
independentes e retorna falso se algum owner/dependente for retido. A sequência de música
ativa também comprova dependência Serial preservada, retorno à shell e recusa
de stop explícito sem desmontar a sessão; `test_shell_app.cpp` executa essa
troca com a aplicação shell real e confirma identidade/linha da sessão no retorno.
`TEST-RT-STOP-ALL-PROTECTED-FAILURE-01..05` combina owner de console, serviço
Serial dependente e falha de teardown independente, verificando continuação,
resultado falso, preservação da cadeia e retry seguro.
`test_music_player.cpp` usa os shims FreeRTOS em
`tests/host/keymap/music_runtime_shim/` para exercitar falhas de fila, semáforo,
alocação de TCB e criação de task, verificando rollback da inicialização.
Os helpers `.music-play-once-harness.py` e `.test-music-play-once-harness.py`
foram rejeitados/supersedidos para execução física e permanecem intocados; não
são a rota aprovada. O novo controller efêmero
`tests/manual/.music-monitor-controller.py` usa exatamente um subprocesso
`idf.py monitor --no-reset -p PORT` como dono serial; stdout/stderr são drenados
em paralelo e capturados byte a byte em arquivo exclusivo modo 0600. Só envia
frames NDJSON via `send` após gate de boot, hash SHA-256 fornecido pelo operador,
versão local/`sys.info`, journal recovery consistente (fallback) e dois uptimes
seguros crescentes. O hash é provenance declarada pelo operador, não verificada
por firmware. Em seguida emite uma vez cada `ui.type music`, `music status`,
`music list` e, após scan completo/estado stopped/track 1/volume válido, no máximo
um `music play 1`; falha, EOF, saída ou timeout encerra sem comando seguinte.
Não há comandos de stop/reset/flash/volume/seek nem retry. O modo de dispositivo
exige `--run-device`; fake tests
`tests/manual/.test-music-monitor-controller.py` cobrem gates negativos, único
play, framing decorado e capture privado. Estes arquivos temporários não são
firmware/CLI de produção. Nenhuma porta, monitor ou playback foi executado nesta
implementação; a revisão independente deve preceder validação física.
O cenário `stop_releases_once` aceita as duas ordens válidas entre o give de
completion e o park do worker: o caller pode tomar o semáforo antes do park, mas
o shim modela `vTaskDeleteWithCaps` suspendendo/aguardando a task antes de liberar
seus recursos; ou o worker pode parkear antes do take. Em ambos os casos exige
completion, park e liberação única de task/fila/semáforo, com fila e semáforo
liberados após completion e task suspensa. Isso protege a ordem de teardown do
deleter FreeRTOS sem impor `park` antes do retorno de `stop()`. `TEST-AUDIO-STOP-TASKSET`
em `music_traceability.md` identifica o caso de caller-wakes-before-park e o de
park-before-take; barreiras explícitas, não sleeps, impõem cada schedule.
`test_music_app.cpp` cobre enumeração e falhas/cancelamento de scan, além de
integrar o stop falho do player ao runtime (foreground/grant retidos até retry)
e reabertura com novo scan/fixture. Também confirma que grants permanecem
válidos durante teardown pendente e são revogados após teardown bem-sucedido.
`tests/host/keymap/test_music_codec_i2s_vendor.cpp` compila as TUs reais
do fork local `components/esp_codec_dev` 1.6.2 com `music_codec_i2s_shim/`;
`main/idf_component.yml` fixa e resolve o override local, que mantém o LICENSE
Apache-2.0 e metadados upstream. O fake modela direção, peer, atividade e falhas
por handle, com trace que identifica o canal. Os dois alvos focados executam
somente esse fork: `test_music_codec_i2s_vendor` caracteriza/controla o
comportamento corrigido atual (não é baseline upstream), e
`test_music_codec_i2s_vendor_acceptance` executa assertions de ordem/falha,
rollback/cleanup de `esp_codec_dev_open/close`. O comportamento upstream sem
patch é sustentado por inspeção prévia de fonte, não por execução/comparação nos
alvos atuais. Nenhum deles entra no agregado `test` nem em `test-build`. O
cenário acceptance verifica traces exatos simplex/duplex, falhas isoladas por
direção/estágio, preferência half-duplex sobre fallback full-duplex, fallback
único/ausência de peer e retry público com formatos distintos observados no
callback. `esp_codec_dev_delete` retorna erro de close e libera somente após
close bem-sucedido; a alteração da assinatura upstream `void` para `int` é uma
quebra de compatibilidade de fonte intencional. Snapshots privados não têm getter público; seus bytes não
são inspecionados, limitação registrada na matriz. Não prova execução ESP-IDF
nem hardware. A matriz está em
`tests/host/keymap/music_traceability.md`.
The read-only post-playback observation route is additive NDJSON
`music.diagnostics` in `cyberdeck_serial_bridge.cpp`; `dispatch_one` routes it
through the same provider-backed branch on host and device (device provider is
the global player's read-only snapshot; host tests inject a snapshot provider).
It never opens/starts the app and returns typed `player_not_running` if unavailable.
The bounded JSON includes a typed failure-stage field. It exposes operation
counts, saturating accumulated `*_time_us`, and actual maximum observed
`*_max_us` for read/decode/codec-start/write, plus pause timing. Player diagnostics are
separate from the UI `snapshot`: `generation` identifies the latest accepted
queued request. Its operation/pause/failure fields reset atomically when that
request is enqueued and belong only to that generation; session lifecycle
`generations_queued/started/retired` remain cumulative until session restart.
Queue-full rejection does not advance generation or queued count. Stop/halt
invalidate active work but do not create a queued generation or erase the latest
generation metrics; retired queued/stale requests contribute only to the
cumulative retired count. Worker metrics/errors publish only when request,
worker snapshot, and current generation all match, including failures before the
first PCM frame. `diagnostics_snapshot(out)` takes lifecycle then
state mutex, matching `start/stop/play`; it performs no hardware/I/O. Operation
timestamps use `esp_timer_get_time()` around worker read/decode/codec-start/write
and pause intervals; route checks performed by either `cyberdeck_audio_output::start()`
or `write()` are returned as optional timing results and aggregated once as an
actual non-throttled check, separately from codec-start, overall-write, and
backend-write series. The throttle fast path is not counted; attempted failed
route checks are. This adds clock reads per
measured stage (per decoded frame for decode/start/write) and none on the UI query. Saturating
aggregation, per-operation max-delta, and pause-interval helpers are
production-shared and deterministically tested (zero/single/multiple samples,
`max<=total`, and total saturation);
the worker clock itself is not injected, so exact runtime pause duration remains
unproven. The snapshot exposes per-stage failure counters (open/id3/decode/read/
codec_start/codec_write/io). Stale queued requests and superseded workers retire
without publishing stale errors. Queue-reset and all concurrent retirement
 schedules remain for independent tester validation. `music_traceability.md` maps TEST-BUG-AUDIO-OBS-01..09 and
TEST-AUDIO-OBS-ROUTE-01..08; this does not replace independent tester validation
or the manual device gate.
The separate `cyberdeck_music_trace.{h,cpp}` is a worker-only 64-slot recorder
using lock-free atomic uint32 fields and per-slot publication validation; it
backs additive read-only NDJSON `music.trace` pagination (16 events/page) without
changing the `music.diagnostics` v1 schema. `test_music_trace` covers ring wrap,
pagination, stress coherence, a host-only publication barrier, and actual
recorder/page `sizeof <= 4096` (host sizes: 2056 B/664 B). Barrier hooks are
preprocessed out of firmware. `trace_snapshot` uses lifecycle `try_lock`, so a
query overlapping stop fails promptly. `test_music_player` verifies worker
generation wiring and `test_serial_ndjson_dispatch` covers route/page bounds.
`music_traceability.md` maps REQ/AC-AUDIO-TEMP-01..06 and TEST-AUDIO-TEMP-01..10;
`test_music_player` now uses a `CYBERDECK_MUSIC_TRACE_TESTING`-only lifecycle
barrier in the real player TU to force snapshot-first and stop-first overlap,
including immediate unavailable response after `shutting_down` is set and after teardown. The
hook is compiled out of firmware; independent tester validation remains due.
Physical trace capture is recorded in the 2026-11-02 observation in the audio
plan/traceability/manual ledger: targeted swaps had no user-reported stutter,
but the bounded ring had lost 10176 events and cannot prove DMA underrun or
causality. Full player acceptance remains separate.
The 2026-11-02 physical Esc controller follow-ups are also recorded in the plan
and `player_traceability.md`: both stopped on local harness instrumentation
failures before any UI/player/playback/Esc command. Neither establishes firmware
failure or stability; the manual gate remains pending.
Subsequent user report records all Esc criteria (active playback, Esc, shell
returned, playback icon hidden, no reboot); exact record is in the audio plan and
`player_traceability.md`. This test manual is user-reported and firmware identity
unconfirmed: one `sys.info` query returned exit 2/no device response. The manual
behavior gate is resolved by reported user acceptance, but not independently
observed. Final review remains `review_incomplete` because gcovr thresholds and
scope guard were not run; do not mark the task complete.
The user separately confirmed physical `P` and the on-screen `Play Selected`
button on firmware SHA-256 `67a2358a14fd3130df0564d272cf68e441ab4bc2ceaf32f43583bb26e8013daa`;
only test/documentation follow-up `09bdd39` changed since that build, with no
production changes. This is scoped evidence, not full player acceptance. Several
normal and rapid swaps were separately reported without stutter; root cause stays
unknown and no functional fix is established. Speaker/jack and other applicable
physical gates remain pending. See the canonical audio plan, manual route and
`player_traceability.md`.
Os três arquivos modificados do fork têm notice destacado `Modified by
cyberdeck5` nos cabeçalhos SPDX, sem remover avisos upstream. A revalidação
física pontual I2S de 2026-11-01 e seus limites estão registrados no plano e na
matriz.
`test_display_views` também linka o TU real `cyberdeck_music_view.cpp` com o shim
LVGL completo; o objeto de teste declara `lvgl.h` e `esp_app_desc.h` como
prerequisitos para rebuild incremental. Cobre layout 720x1280/1280x720 e resize por
`LV_EVENT_SIZE_CHANGED`, bounds de surface/controles/lista, scroll vertical das
64 faixas e isolamento do scroll: surface, cards, controles, parent content e
itens da lista ficam sem scroll/scrollbar/chain, enquanto somente a lista tem
`LV_DIR_VER`/scrollbar automático sem chaining. Verifica também o rodapé fixo:
quatro filhos na surface (`title_`, `now_playing_`, `list_`, `footer_`), texto
exato por orientação (`kMusicControlsHint` sem `\n` em paisagem e a quebra única
após `seek` em retrato), cor `kMuted` #8A8A8A, `LV_LABEL_LONG_MODE_DOTS`,
geometria `(pad, height - pad - footer_height)` com `footer_height` de `line`
em paisagem e `2 * line + 2` em retrato, e ausência de sobreposição com os dois
cartões em retrato (696x1203) e paisagem (1256x643). Cada linha renderizada do
rodapé precisa caber na largura do label (avanço do shim 11 px/char, conservador
frente aos 10,8125 px/char reais; a truncagem DOTS real não é renderizada no
host). Os nove botões têm no mínimo
44x44 px nas duas orientações; labels com truncagem por pontos permanecem dentro
dos botões, e a matriz de conteúdo/controles sem sobreposição é verificada em
ambas. Resize percorre portrait→landscape→portrait→landscape. TEST-MUSIC-FOOTER-GUARD
prova no shim que o texto do rodapé só é reaplicado quando a orientação muda:
`layout()` repete o valor num mesmo tamanho (marcador plantado em `text` sobrevive
a `render()`, que chama `layout()`) e a troca de orientação seguinte restaura a
dica correta; `destroy()` + `create()` na mesma orientação comprova o reset de
`footer_landscape_` (rótulo novo nasce vazio). Nomes de faixa longos ficam
visualmente limitados ao slot, mantendo o texto completo no label. A fixture modela root, system bar
e content como irmãos, verificando parent da view e bounds absolutos sem
sobreposição do header. Também cobre progresso, callback de seleção/comando,
  bloqueio de controles com Command aberto e destroy/recreate. O slider usa permille; a integração converte
para segundos do comando `seek`, protegido por `test_music_scan_opendir_contract.py`.
O caso REQ-PLAYER-LAYOUT-READABLE também fixa que status com mais de três linhas
retém somente as três primeiras, limita a altura e mantém a label dentro do card.
AC-MUSIC-13 fixa também a grade de controles: as linhas são separadas por
`row_gap = pad` (4 px, igual ao gap entre colunas) e o bloco é ancorado por
`lv_obj_get_content_height(now_playing_)` com o mesmo inset de 8 px do
`x`, em retrato (2 colunas/4 linhas) e paisagem (3 colunas/3 linhas).
A surface de música é explicitamente excluída do layout do pai e ancorada em
  (0,0) dentro do content_ da shell, para não herdar o deslocamento do fluxo flex
  nem cobrir header/área inferior; o teste modela content_ deslocado e calcula
  bounds físicos absolutos de painéis, botões e labels em paisagem.
Input físico/virtual real continua no roteiro manual. O shim implementa as APIs de
scroll/slider/textarea usadas pelo TU; o TU permanece no scope guard sem allowlist.
O controller puro `cyberdeck_music_command_input.{h,cpp}` é compartilhado pela
UI (`cyberdeck_ui.cpp`) e pelo host (`test_music_command_controller`): mantém
campo aberto/feedback, edição UTF-8 bounded a 96 bytes, cursor, Backspace/Delete,
`set_feedback(std::string_view)` bounded (truncamento sem dividir codepoint) usado
quando `music_command_close_player` falha ao fechar o app — a view e o foreground
permanecem ativos, o timer `process_music_status` concatena `feedback()` e a
reabertura do view limpa a mensagem; `open()` também limpa o feedback,
Enter por callback exclusivo do app e prioridade de Escape. O alvo focal cobre
dispatch único/erro/escape/limites; `test_music_app` integra o mesmo seam com
`application::player_command("status")` real. `player_traceability.md` rastreia
TEST-MUSIC-COMMAND-CONTROLLER; roteiro manual cobre teclado real e preservação
da shell. O browser fase 1 vive em
`include/apps/music/cyberdeck_music_browser.h` e
`src/apps/music/cyberdeck_music_browser.cpp`: modelo independente da fila com
path/snapshot bounded, entries directory/MP3 e seleção própria; o scanner
enumera apenas filhos diretos em `/musica`, resolve componentes com `openat`/
`O_NOFOLLOW`, valida tipo por `fstatat`/`fstat`, ordena nomes e retorna até 64
entradas com truncation determinística. A tabela `browser_scan_ops` injeta
operações para falhas host; `test_music_browser.cpp` executa a implementação
real. O alvo focal `test_music_browser` não integra o agregado. O workflow
Quality Gate aplica clang-format somente a esse header, source e teste novos;
TUs legados do player/view permanecem fora do gate. CMake registra a TU no
firmware. Fase 2 integra aditivamente no `application` API de scan,
snapshot, seleção e estado ativo; o worker compartilhado alterna entre modo
legacy/browser, mas seus flags de coordenação não alimentam o status legado:
running/attempted/result/truncation da fila são exclusivos ao scan legacy, e o
browser usa `browser_scan_state`/snapshot próprios. A publicação browser continua
atômica sob o mutex existente, sem alterar fila/player nem comandos/view/input.
`test_music_app` liga app e scanner reais a fake player e operações POSIX de
fixture. O worker browser aloca um único `browser_snapshot` de capacidade máxima
por callbacks em `browser_scan_ops`, mantém o staging privado via RAII e publica
sob `scan_publication_mutex_` somente após enumeração bem-sucedida. A aritmética
de tamanho falha fechado em overflow e o limite é 64 entradas; falha de alocação,
scan ou cancelamento preserva o snapshot publicado. `browser_model::replace_listing`
valida antes de copiar sem criar outro modelo/snapshot temporário na stack; a
admissão valida o path sem copiar `browser_model`. O scanner público preserva
out em falha usando o mesmo allocator seam. `test_music_app` injeta falha de
alocação e barreiras determinísticas em alocação/enumeration para testar
preservação, cancel/join, lease e reopen; `test_music_browser` cobre capacidade
máxima e overflow. No ESP32-P4 `browser_snapshot` é 8592 B; coder mediu no ELF
pós-fix `scan_entry` 16 B, `scan_browser_sync` 112 B e
`scan_browser_directory_into` 176 B com `-fstack-usage`; sort/callback library
frames não estão incluídos nesses individuais. O ELF/stack evidence e o frame
pré-fix estão em `tests/host/keymap/player_traceability.md`; validação física
continua bloqueada.
Fase 3 integra a view LVGL e input/actions: raiz `/musica`, `..`
sintético somente em subpastas, seleção por índice visual com offset removido
antes de `browser_select`, navegação sem playback, Enter-toggle e P/Play Selected
resolvidos pelo path completo para o índice correto da queue recursiva. Ações não
usam índice visual como queue index; controles/comandos anteriores permanecem.
`test_display_views`, `test_music_app` e `test_music_scan_opendir_contract.py`
cobrem respectivamente view/seleção, resolução app path→queue e wiring estrutural.
`test_music_app` navega também até `/musica/cancel-case` e verifica que
`after.mp3` é resolvida pelo path completo no queue recursivo e selecionada
corretamente, independentemente do índice visual do browser. O contrato
`test_music_scan_opendir_contract.py` também fixa o wiring do offset sintético
`..`, rejeição de snapshot/diretório obsoleto e a distinção entre navegação de
pasta, toggle Enter e ação Play Selected.
`cyberdeck_ui.cpp` mantém um único `browser_snapshot` estático BSS para os
consumidores LVGL. `refresh_music_browser_snapshot()` copia via API atômica do
app; timer/render/navegação/seleção consomem o mesmo buffer sincronicamente no
contexto LVGL, sem retenção entre callbacks ou cópias de 8592 B na stack.
`test_music_scan_stack_contract.py` também protege todos esses callers e rejeita
qualquer snapshot local na UI (TEST-MUSIC-SCAN-UI-SNAPSHOT-07).
Fase 3 está implementada no snapshot atual; os alvos focados passaram no ciclo
de implementação, mas validação independente permanece pendente.
A view de música usa somente cores grayscale e o teste LVGL real
confirma seus estilos. Como o tema default está em modo light
(`CONFIG_LV_THEME_DEFAULT_DARK` não é setado), todo `lv_btn` herda `radius` 8–16
e um shadow cinza; as linhas da biblioteca e o botão de música do header zeram
`radius`, `outline_width`, `shadow_width` e `shadow_opa` (`LV_OPA_TRANSP`) para
não desenhar a cápsula/arcos claros. Os botões de controle de 44 px não mudam.
Os literais de UI do player ficam restritos à cobertura de `cyberdeck_font`
(`0x20–0x7E`, `0xA0–0xFF` e o bloco esparso de ícones `0xF067–0xF293`): rótulos de
seek/volume e o separador título/artista usam ASCII, porque U+2212 MINUS SIGN,
U+2014 EM DASH e as setas U+2190–U+2193 não têm glifo e renderizam caixa.
`tests/host/keymap/test_music_player_ui_contract.py` (alvo `.PHONY` sem artefato
`_bin`, presente no agregado `test`) resolve a cobertura real a partir de
`cyberdeck_font.c` — `range_start`/`range_length` dos cmaps FORMAT0 e os offsets
de `unicode_list_*` dos cmaps SPARSE, sem lista fixa — e varre todos os `*.cpp` de
`platform/display` mais `cyberdeck_music_app.cpp`, ignorando comentários e
conteúdo dinâmico de faixas. Além dos literais, resolve cada `LV_SYMBOL_*` usado
na UI pelo mapa versionado `tests/host/keymap/lv_symbol_codepoints.json` e falha
quando o glifo renderizado não
está coberto; a única isenção é um `strcmp`/`strncmp`/`strcasecmp` cujo outro
argumento é uma variável atribuída de `lv_keyboard_get_button_text()` na mesma
função (texto pintado pela fonte do próprio widget). Não existe allowlist de
símbolo, e a isenção não alcança um render que apenas compartilha o statement da
comparação, uma comparação com operando alheio, nem outra função do mesmo TU
(o corpo é resolvido por chaves e falha fechado). O módulo
`tests/host/keymap/lv_symbol_map.py` é a fonte única do mapa nome→codepoint: faz
parse do literal UTF-8 de `lv_symbol_def.h`, ignora comentários, valida
duplicatas/hex/faixa Font Awesome (`0xF000–0xF8FF`, com `LV_SYMBOL_BULLET`
U+2022 documentado como exceção) e serializa o arquivo versionado
`lv_symbol_codepoints.json` via `--write`. O contrato consome apenas o JSON, pois
`managed_components/` é gitignored e não existe quando o agregado roda na CI antes
do warm-up ESP-IDF. O alvo `.PHONY` `verify_lv_symbol_codepoints` (fora do
agregado `test`) reparseia o header e falha em drift; sem o header imprime `SKIP`
e sai 0. A CI executa o alvo irmão `verify_lv_symbol_codepoints_strict`
(`--verify --strict`) após `Prepare ESP-Hosted CPU-staging`: nele a ausência do
header é falha, para que um warm-up que não materialize `managed_components/` não
deixe o gate verde sem checar drift. Ambos reportam erro explicável e rc≠0 (sem
traceback) para JSON inválido, corpo de macro não escapado (UTF-8 cru), corpo que
decodifica para mais de um code point e mapa ausente. É por isso que o botão de música
do header usa ASCII `>` em vez de `LV_SYMBOL_PLAY` (U+F04B) e a dica de controles
do player é ASCII e única, definida em `cyberdeck_music_view.cpp`
(`kMusicControlsHint`) como rodapé fixo da view — o `cyberdeck_ui.cpp` não a
concatena mais ao texto de status. O mesmo alvo fixa o layout das linhas da biblioteca: `pad_all`/`pad_row`/`pad_column` zerados
na linha (o tema `styles.btn` aplica `PAD_SMALL`/`PAD_DEF` e cortava a base do
glifo), rótulo com altura derivada de `row_height`/`lv_font_get_line_height`,
centrado por `(row_height - track_label_height) / 2` e com inset horizontal de
6 px, mantendo `LV_LABEL_LONG_MODE_DOTS`, a altura de linha e os botões de 44 px.
Como o tema default é light, o alvo também exige `radius`, `outline_width`,
`shadow_width` e `shadow_opa` (`LV_OPA_TRANSP`) zerados na linha e no botão de
música do header, com provas de mutação para cada canal.
O contrato também fixa a grade de controles do player (`controls_grid_issues`):
`const int row_gap = pad;`, `controls_height` reservando `row_gap * (control_rows - 1)`,
linhas posicionadas com `row * (button_height + row_gap)`, `controls_area` clampado
por `content_height` e o bloco em `content_height - controls_area - 8`. As mutações
"sem gaps" (`button_height * control_rows`, ou `row_gap = 0`) e "âncora pelo cartão"
(`card_height - controls_area - 8`) são rejeitadas com mensagem explícita; o mesmo
alvo cobre o inset simétrico dos cartões descrito acima.
O contrato rejeita por mutação U+2212/U+2014 reintroduzidos, as setas na dica de
controles, `LV_SYMBOL_PLAY` renderizado (inclusive dentro do handler do teclado
virtual, num render que compartilha statement com a comparação, num ternário e em
função irmã do mesmo TU), o padrão antigo
`pos(0,0)` com largura cheia, a volta do radius/shadow do tema e um alvo de header
fora de 26x36; `test_display_views` também verifica no shim que as
64 linhas têm padding e chrome zerados, com rótulo deslocado/centrado, e que o
botão do header mantém 26x36 e o clique.
O manager fica em estado de abertura após `open()` e só aceita ações depois de
`activate()`, chamado após criar/renderizar a view; input antecipado é consumido
sem playback. A UI roteia teclado físico/virtual pelo foreground de música já
ativo antes do pump de 250 ms, evitando que Enter precoce caia na shell. O
dispatcher captura geração no submit e invalida pendências na ativação/desativação;
cada callback LVGL recebe uma identidade opaca monotônica, codificada em `uintptr_t`,
e busca o ticket estático bounded ativo por essa identidade antes de tocar fila,
evento ou ticket. Identidades nunca reciclam; ao atingir `UINTPTR_MAX`, novas
submissões falham fechado, sem wrap. Stop limpa ownership do evento, mas retém
ticket até callback stale; callback tardio/duplicado cuja identidade já foi
retirada retorna sem tocar a fila da sessão reaberta. `test_keyboard_dispatch`
cobre stale discard, pós-invalidação, stop/reopen, FIFO, overflow, rollback,
exaustão/recuperação de slots, schedules submit/invalidate, callback claimado
bloqueado durante stop/reopen e invocação duplicada após reuso do slot, usando
barreiras/CV sem sleeps; TEST-KEY-PLAYER-13 protege identidade não reciclável.
TEST-KEY-PLAYER-14 semeia `UINTPTR_MAX` por um seam privado de host condicionado
a `!ESP_PLATFORM`, verificando admissão do último ID, falha fechada posterior,
callback duplicado, fila vazia e limpeza dos tickets. O alvo
`test_keyboard_dispatch` compila o teste e a implementação real como TUs
separadas, com objetos/depfiles incrementais conforme o baseline imutável.
`player_traceability.md` mapeia
TEST-KEY-PLAYER-01..14.
`cyberdeck_music_header_visibility.{h,cpp}` implementa a decisão pura
`should_show(foreground, playback_state)`, usada por `process_music_status` na
UI e por `test_music_header_visibility.cpp`: playing/paused mostram somente em
foreground music; stopped/error ocultam. Um close bem-sucedido muda foreground
antes do próximo tick, ocultando mesmo com snapshot stale; falha conserva
foreground e playback visível. `test_music_player_teardown_contract.py` protege
o wiring UI→seam e `test_music_manager` cobre ownership de close success/failure.
`player_traceability.md` mapeia REQ-MUSIC-HEADER-STATE e os cenários de close;
`TEST-MUSIC-HEADER-PHYSICAL-ESC` segue manual.
O alvo `test_music_header_visibility` agora grava e executa
`test_music_header_visibility_bin` compilado com `--coverage`, incluído em
`BINS`; assim o TU de produção `cyberdeck_music_header_visibility.cpp` aparece
no gcovr JSON sem ampliar a allowlist do scope guard.
Ao ficar visível, a surface é movida à frente da textarea criada posteriormente;
`test_display_views` cria um irmão terminal posterior, confirma que ele começa
no topo e que a surface passa ao último filho após ficar visível. O shim host de
`lv_obj_move_foreground` modela essa reordenação removendo e anexando o objeto.
O contrato `test_music_scan_opendir_contract.py` protege o roteamento (incluindo
setas remapeadas, ambos os sinais de +/- nos caminhos físico e virtual, N sem
binding e P físico→play-selected com precedência do campo Command), mas é estrutural e não prova eventos LVGL
ou teclado real. `test_music_manager` cobre o mapeamento. `test_display_views` cobre bounds, highlight e scroll de seleção sem
playback. `player_traceability.md` relaciona REQ-MUSIC-KEYS-01..05 aos testes
TEST-MUSIC-KEYS-MAPPING/BOUNDS/LIST/REMOVED/REGRESSION/HINT.
Enter é despachado pelo manager como toggle para `application::toggle_selected`:
valida consistência de contagens e índice antes de qualquer efeito; playing→pause,
paused→resume, stopped inicia a seleção válida, e error/enum desconhecido são
no-op. Mismatch também é no-op em playing/paused/stopped. `test_music_app` cobre
estados, início selecionado, fila/índices inválidos, mismatch por estado, error
e enum fora do domínio sem chamada de player ou mutação de seleção; matriz
`player_traceability.md` e cenário Tab5 seção 6 documentam os requisitos
aditivos. A ação separada `application::play_selected` também admite somente
playing/paused/stopped antes de validar fila ou alterar seleção; error e enum fora
do domínio são rejeitados sem chamada de player nem mutação de seleção
(`TEST-MUSIC-PLAY-SELECTED-05`). A validação física permanece pendente.
`cyberdeck_music_view::render` não pode substituir uma seleção local ainda não
confirmada pelo player por um snapshot anterior: setas/clique marcam a seleção
pendente até o status convergir. `test_display_views` integra o TU real da view
com um fake app/player, intercalando status antigo antes do toggle parado e
verificando highlight e path para ambas as formas de seleção; também reduz a fila
com seleção pendente, verifica que faixa oculta não fica destacada e que uma
seleção válida posterior converge. Pause/resume seguem cobertos por
`test_music_app`. A view TU não oferece seam para rejeição real do comando de
seleção pelo app/manager; esse caso permanece limitação de integração.
O runtime conserva estado foreground, grant
e quota quando teardown falha, para que stop/join possa ser repetido sem liberar
recursos vivos; somente teardown bem-sucedido revoga o grant e registra o app
como parado. A rastreabilidade da
surface, adapter e lifecycle fica em `tests/host/keymap/player_traceability.md`.
Essa matriz também contém `REQ-MUSIC-BROWSE-01..05` /
`AC-MUSIC-BROWSE-01..06` com fases explícitas. Tester confirmou Fase 1 no
snapshot HEAD `a6f797bdca5bd8f4b3a9d43804dd86ee5d7927be`, snapshot composto
`0042e5655c3c1c4c3757b67039be74d6ea298f7d14e193daa323b7ef197fa4c9`:
49 browser checks + ASan/UBSan, 223 app checks e contrato 20/20. Fase 2 cobre
API/app state e publicação atômica; Fase 3 actions/view/input.
`player_traceability.md` também registra TEST-MUSIC-SCAN-STACK-FRAME-01..06
como especificação pré-correção do stack fault observado em `music_scan`; nova
abertura física está bloqueada sem autorização humana após review/build.
`test_term_dump_cli.py` cobre o uso de diretório temporário portátil e privado
na gravação dos logs recuperados por `events.read`.

Os 27 candidatos finais (shell/runtime, editor, diagnóstico de rede, bateria,
cat, BLE, display, known hosts e poweroff) usam objetos e depfiles próprios
`*_MIG_OBJS` no `Makefile`, mantendo a ordem e as flags de link de cada cenário.
`tests/host/keymap/test_incremental_final_contract.py` compara os 27 conjuntos
de TUs/flags e ordem de link à fixture imutável
`tests/host/keymap/incremental_final_baseline.json` extraída das receitas no
commit `59f4758`, verifica 176 depfiles, `BINS`, wrappers, agregado e limpeza;
o alvo `test_incremental_final_contract` roda no agregado após o build. O
inventário de executáveis é derivado das receitas dos wrappers `.PHONY` já
expandidas (forma literal `./test_x_bin` e forma indireta `./$(X_BIN)`), de modo
que um artefato ausente de `BINS`/`clean` falha o contrato sem pinar contagem ou
nome — inclusive quando a declaração `BINS +=` precede a definição da variável.
`test_shell_help_contract.py` reconcilia metadados aprovados de help, incluindo
`music select <index>`, com manifests de produção e fixtures comportamentais.
O manifesto de música declara somente `music` como comando de abertura; o alias
`player` não abre a aplicação nem é anunciado no help. `test_music_app.cpp`
cobre que `music` abre e `player` não é alias/não abre, enquanto os testes de help
validam os goldens e a reconciliação estrutural; os demais comandos musicais
continuam declarados em `cyberdeck_music_app.cpp`.
Os contratos `test_window_manager_contract.py` e `test_coverage_scope_guard.py`
verificam as ligações por objeto/depfile após a migração, sem exigir a receita
monolítica antiga.

O progresso é de 59/59 candidatos originalmente monolíticos elegíveis;
nenhum permanece pendente.
Os 13 alvos per-TU que já eram incrementais antes desta tarefa não integram esse
denominador. Também ficam excluídos os alvos inelegíveis `test_event_log_shim`,
`test_cat_worker_runtime` e `test_app_runtime_tsan`, e os objetos
`test_cat_runtime_*.o`. O inventário de alvos e objetos permanece no Makefile.

Os alvos excluídos `test_event_log_shim`, `test_cat_worker_runtime` e
`test_app_runtime_tsan` continuam com suas regras próprias; os objetos
`test_cat_runtime_*.o` não foram migrados. O alvo composto
`test_ble_bond_reconnect` depende e executa os
artefatos `_bin` de state machine, event dispatch e store, além dos dois
contratos, sem duplicar os cenários no agregado.

## Política pura do portal SD (fase de autenticação/lifecycle)

`cyberdeck_portal_app.{h,cpp}` declara o app compilado de serviço
`cyberdeck.portal`, com manifesto próprio (`1.0.0`), comando `portal`,
dependência de `cyberdeck.wifi` e recursos display/input/storage/network.
`cyberdeck_system_apps.cpp` registra o app no runtime (capacidade agora 22
em runtime e quota); o despacho usa o mesmo catálogo dos demais apps.
`start()` só valida grants e não inicia listener nem acessa o SD;
`execute()` recusa a abertura se a porta assíncrona `bind_open` ainda não
estiver instalada. `mark_closed` é chamado apenas quando o fechamento confirma listener parado,
gate SD reaberto e owners restaurados (política em
`apps/portal/cyberdeck_portal_close_policy.h`); `stop()` recusa liberar o
serviço enquanto houver uma abertura pendente. O comando abre pelo lifecycle
descrito abaixo (tela física, grant exclusivo e restauração); a versão corrente
`version.txt` é `1.20.0`.
O contrato `test_shell_help_contract.py` e o teste `test_shell_help.cpp`
incluem o manifesto e o help de `portal` sem executar a ativação;
`test_app_runtime` liga o TU real do app e cobre comando sem porta (rejeição),
abertura assíncrona simulada, rejeição duplicada e retenção do serviço até o
ACK de fechamento. Nenhum teste simula a exclusividade física do SD.
`apps/portal/cyberdeck_portal_view_ui.h` e a integração em
`platform/display/cyberdeck_ui.cpp` disponibilizam uma tela LVGL exclusiva no
`s_menu` (mesmo padrão do modal OTA: o window manager é dono da árvore e apaga os filhos no teardown, e a tela fica visível em `ui.dump`/`screen.dump`): `bind_close` exige callback não bloqueante; `show_preparing`
oculta endereço/código; `show_active` exige `portal::http::active()` antes de
mostrar o endereço e o código de seis caracteres; `show_failed` apaga ambos.
`Fechar` por toque só aceita `LV_INDEV_TYPE_POINTER` real; Enter/Esc só
solicitam saída para `event_origin::physical`. O callback apenas agenda o
fechamento e a tela permanece até `finish_close` após ACK externo e gate SD
normal reaberto; deinit recusa destruir a UI enquanto a tela estiver visível.
As chamadas devem ocorrer na task LVGL; o worker nunca a invoca diretamente:
`platform/display/cyberdeck_ui.cpp` expõe portas (`portal_show_*`) que tomam o
display lock e apenas delegam ao `view_ui`.

`components/cyberdeck/include/apps/portal/cyberdeck_portal_lifecycle.h` +
`src/apps/portal/cyberdeck_portal_lifecycle.cpp` ligam o comando ao handoff:
`request_open`/`request_close` só enfileiram (task LVGL); o worker
`portal_life` chama `orchestrator::request` com as 20 portas reais (fence de
input, fence da admissão de cliques sem parar a ponte USB, HTTP normal fase 1/2, OTA, image, music, cat,
completion, survey export, audit drain/quiesce, SSH, time sync, predrain Wi-Fi,
`event_log_portal_pause`, `begin_close`/`drain`/`recheck`, clock e launch) num
único orçamento de 15 s. `ready_to_grant` → `issue_portal_grant_global` +
`http::start` + tela com endereço/código (apagado depois do uso). `Fechar`
para o listener, revoga o grant, reabre o gate (`reopen_after_portal_global`,
com `abort_portal_close_global` para falha pré-grant) e só então restaura os
owners e chama `finish_close`. Falha em qualquer passo mostra a tela de erro,
reverte o gate e restaura os owners. Depois de um fechamento (ou de uma falha
já restaurada) o lifecycle chama `orchestrator::reset()`, que só aceita a
reabertura quando a sequência anterior está terminal, o worker foi juntado e o
gate SD normal voltou; assim `portal` pode ser aberto várias vezes por boot,
cada vez com grant e código novos. `reset()` durante uma sequência em execução
é recusado, e a restauração também religa o listener OTA (`cyberdeck_ota::start`),
que o `resume_after_portal` sozinho deixa parado.

`components/cyberdeck/include/apps/portal/cyberdeck_portal_http.h` e
`src/apps/portal/cyberdeck_portal_http.cpp` implementam um servidor HTTP
separado na porta 8081, iniciado pelo lifecycle do portal (abaixo). `start()` exige
`portal_grant` autorizado pelo coordenador global e retorna um código de seis
caracteres apenas ao chamador físico; sem grant o servidor não sobe. O site
`GET /portal` autentica em `POST /portal/login`, que emite uma sessão RAM
efêmera (cookie HttpOnly/SameSite=Strict, 30 min) após o código, com limite
de tentativas global por ativação e verificador SHA-256 salgado em RAM.
`GET /portal/list`, `POST /portal/download` (form nativo, sem blob
proporcional ao arquivo), `POST /portal/upload` e `POST /portal/mkdir`
(max_uri_handlers 6) exigem cookie; upload e mkdir exigem também token CSRF
recebido no login. `mkdir` cria **um** nível dentro de um pai existente
(`fat::create_directory` → `create_directory_at`, `mkdir` no VFS, nunca
recursivo), responde 201, 409 para nome existente, 404 para pai ausente e 400
para path inválido (traversal/relativo). Listagem/upload usam path UTF-8 em
Base64 no cabeçalho para não depender do limite de URI de 128 bytes; o
download decodifica `path=` de um formulário URL-encoded no corpo.
O upload transmite bytes crus, recebe `X-Portal-Path` e `X-Portal-SHA256`,
recalcula o digest no adapter FAT antes da publicação e não sobrescreve.
O site calcula SHA-256 incremental em JavaScript puro (WebCrypto não está
disponível em origem HTTP da LAN); a listagem é paginada e escapa JSON.
A apresentação do site vive no próprio literal `k_page` (HTML/CSS inline, sem
recurso externo porque a CSP mantém `default-src 'none'`): tipografia monospace
de sistema, casca fluida até 90 rem, grade de listagem `auto-fill` com
`minmax(min(100%,22rem),1fr)` para aproveitar a largura no desktop sem
ultrapassar a viewport no móvel, quebra de nomes/paths longos (`overflow-wrap`),
`[hidden]{display:none!important}` para a listagem continuar oculta antes do
login e foco visível em `:focus-visible`. Os ids e os handlers do script são a
interface do layout: o CSS pode mudar, a marcação que o JS consulta não.
`stop()` fecha a admissão, para o listener, drena operações e libera o grant;
erro retém o grant para impedir reabertura prematura do SD normal. O ciclo real
(abrir, site, fechar, reabrir) foi validado no Tab5 em 01/dez/2026.
`cyberdeck_portal_close_runner.{h,cpp}` concentra as duas decisões do
fechamento que antes viviam no worker ESP-only: o que o resultado de uma
tentativa implica (`release` vs. pendência anunciada/silenciosa) e quando a
retentativa é devida (período, wrap de tick, nenhuma repetição depois de
`complete`, período 0 nunca gira). O relógio é injetado, então
`test_portal_close_runner` exercita no host a recuperação que o hardware não
consegue provocar: cinco falhas de superfície seguidas, retentativa até
`complete`, liberação única e nova sessão sem estado pendente.
`cyberdeck_portal_fault_injection.{h,cpp}` é o módulo puro da injeção de
diagnóstico (tokens `listener`/`gate`/`restore`/`surface`, orçamento que se
desarma sozinho), coberto por `test_portal_fault_injection`.
`CONFIG_CYBERDECK_PORTAL_FAULT_INJECTION` (Kconfig, default **n**) habilita o
comando `portal.debug_fail <gate> --count N` na ponte USB: o worker consome uma
falha por tentativa e sobrescreve o resultado do gate **depois** de ele rodar de
verdade. O comando, o gancho e a declaração no header existem apenas dentro do
`#if` da opção, e o contrato estrutural falha se algum deles escapar do guard.
Validado no Tab5 (fw 1.21.0 + opção ligada): `surface --count 2`, um toque em
Fechar, `Portal pendente` e recuperação automática em ~1–2 s, `:8081` fora,
`:80`/`:8080` de volta, uptime monotônico; no release (opção desligada) o
comando responde `unknown_type`.

`test_portal_http_contract.py` fixa o que só o adapter HTTP pode errar: fence
de peer LAN + grant autorizado em toda rota, cookie de sessão e CSRF
(comparação em tempo constante), 409 sem sobrescrita em upload e mkdir, upload
publicado apenas com corpo completo e SHA-256 conferido, tabela de seis rotas e
limpeza de sessão/CSRF/credencial em `stop()`. Ele também guarda a página
servida: ids únicos de cada elemento que o script consulta, handlers preservados,
listagem oculta antes do login (incluindo a prioridade do `[hidden]` sobre as
regras de display), pilha monospace terminando em `monospace`, ausência de
recurso externo no CSS, breakpoint de desktop, grade fluida que não força coluna
maior que a viewport, quebra de nomes longos em `#items button`/`#path` e foco
visível. A TU em si é allowlistada no
`coverage_scope_guard` porque depende de `esp_http_server`/LWIP/FreeRTOS.
`cyberdeck_portal_close_policy.h` decide o resultado de cada tentativa de
fechamento: só `complete` libera o app, esconde a tela e rearma o handoff;
`retry_listener`/`retry_gate`/`retry_restore`/`retry_surface` mantêm a tela
com **Fechar** reabilitado e uma linha explicando o motivo (inclusive o nome do
owner que falhou, quando a falha é de restauração). Além do toque, o próprio worker repete a sequência a cada 1 s
(`close_runner::runner::due`/`publish`) enquanto o último outcome não for
`complete`; a recuperação não depende de o botão estar visível, cenário em que
a UI recusa novos pedidos de fechamento. A retentativa automática roda
`close_portal(false)`: refaz a tela e as etapas, mas não reanuncia a falha no
terminal uma vez por segundo (nem a mensagem genérica nem o detalhe do owner).
Cada tentativa publica o outcome no runner antes de ramificar, então uma
retentativa que finalmente confirma grava `complete` e para;
`finalize_open()` chama `clear()` ao ativar um novo portal, para nenhum pendente
de uma sessão anterior fechar o portal seguinte.
`restore_owners()` rastreia por bit quais owners foram realmente quiescidos e só
considera a restauração completa quando todos os bits voltaram. O log
persistente é o único que exige repetir a **chamada** de retomada
(`k_log_resume_attempts` = 3, janela de 3 s + 1,2 s entre tentativas): só ela
devolve o logger a OPEN; a task dele apenas reabre o arquivo. A retomada do
clique sintético refaz a prova (`pause_for_serial_stop`) antes de consumir
`resume_after_serial_start`, porque a primeira tentativa consome a prova mesmo
quando falha.

`platform/logging/event_log.{h,cpp}` ganhou
`event_log_portal_pause(timeout_ms)`/`event_log_portal_resume(timeout_ms)`
para o modo sem reboot: a pausa deixa de admitir registros, drena os já
enfileirados (incluindo durable), sincroniza e fecha o escritor binário e
aguarda o texto terminar; timeout conserva o pedido de pausa. A retomada
somente ocorre após o gate global do SD reabrir, reabre o binário no worker e
confirma o texto. É o owner `log` do handoff do portal: o lifecycle chama a pausa antes de
`begin_close` e a retomada (com até 3 tentativas da própria chamada) depois do
gate SD reaberto. Erros de I/O continuam fail-closed; `test_event_log_runtime`
cobre pausa, bloqueio durante CLOSED e retomada.
O estado `Lifecycle::PAUSED` sela a admissão por CAS antes do drain; o flag
de pausa isolado não impediria um produtor já em corrida de enfileirar depois
do ACK.
`portal_predrain::resume_after_portal(sd_open)` e
`wifi_mgr_resume_sd_after_portal(timeout_ms)` reabrem a admissão Wi-Fi apenas
depois de o gate normal do SD reabrir, sob o mutex de eventos, sem apagar
pendências ou credenciais. O fence continua fail-closed em timeout até esse
ACK; os dois são chamados pelo `restore_owners()` do lifecycle na saída do
portal.
`cyberdeck_sd_io::coordinator::reopen_after_portal(owner)` mantém o `reopen`
original restrito a CLOSING: a saída de CLOSED só aceita o dono do fechamento
após revogação/drenagem do grant, sem operações vivas nem falha de persistência.
Depois de `revoke_and_drain` expirar, o coordenador retém o token da geração
revogada até o reopen: se a última operação terminar entre tentativas, o
mesmo grant recebe ACK `drained` na repetição e pode liberar o handle. Tokens
de outras gerações não recebem esse ACK; o reopen limpa a identidade retida.
`abort_portal_close(owner)` é o rollback de um handoff que drenou o gate e
terminou em `failed_closed` antes de qualquer grant: sai de CLOSED para OPEN
somente para o dono do fechamento, sem grant/admissão abertos, sem operação
viva e sem falha de persistência; uma ativação já revogada continua exigindo
`reopen_after_portal` (ou reboot). O lifecycle usa `abort_portal_close` como
rollback de um handoff que falhou antes do grant, e `reopen_after_portal`
quando já houve revogação.
`normal_access_ready()` e `global_normal_access_ready()` consultam sob o mesmo
mutex o gate OPEN, a ausência de grant vivo e de falha de persistência;
sem coordenador global vinculado a resposta é false. A saída do portal usa
essa condição para autorizar a restauração dos owners e antes de esconder a
tela.
`test_sd_io_coordinator` cobre a recusa antes da revogação e um segundo ciclo;
`test_event_log_runtime` cobre pausa, bloqueio durante CLOSED e retomada do
writer no mesmo boot, usando o relógio virtual do harness.

`components/cyberdeck/include/apps/portal/cyberdeck_portal_policy.h` e
`src/apps/portal/cyberdeck_portal_policy.cpp` contêm apenas credencial,
throttling configurável, sessões com armazenamento bounded fornecido pelo caller
e máquina OFF/ACTIVATING/ACTIVE/EXIT. A senha tem seis caracteres escolhidos
uniformemente do alfabeto definido no header; entrada normaliza somente ASCII
minúsculo. O segredo persistente é representado por salt+verifier e a derivação
criptográfica e RNG são seams injetáveis; NVS/ESP, HTTP, SD e UI não fazem parte
deste módulo. A admissão local é um argumento explícito da transição. A sessão
usa token RNG, expiração e geração, sem armazenamento estático/global; falta de
slot falha fechado, logout revoga token individual ou todos. Falha de criação
de credencial invalida o verificador anterior antes de tentar rotação.
`exit_local` fecha a admissão e mantém ambos os runtimes bloqueados em EXIT;
somente `exit_complete`, emitido depois de parar o site, drenar os pedidos e
restaurar os donos normais, retorna a OFF sem reboot. Falha de ativação também
permanece em EXIT até esse ACK; rollback comprovado durante ACTIVATING pode
voltar diretamente a OFF. Não há consumidor de `exit_complete` no firmware
ainda: a transição pura não constitui prova de isolamento ou restauração.
`test_portal_policy.cpp` exercita N-1/N/N+1 de credencial e
throttle, geração/derivação, expiração/revogação/generation de sessão e transições.
`rate_limited(state, now, policy)` também falha fechado quando threshold, janela
ou cooldown são zero; o chamador precisa consultar essa decisão antes de aceitar
credenciais.
O RNG/derivador determinístico do teste verifica contrato, não fornece prova de
segurança criptográfica. Este estágio não inicia servidor nem integra o portal.

`components/cyberdeck/include/apps/portal/cyberdeck_portal_fs.h` e
`src/apps/portal/cyberdeck_portal_fs.cpp` fornecem a camada de path e filesystem
read, testável por callbacks. Paths absolutos são validados sem normalizar
traversal; os testes POSIX de host usam handles parentais e `openat` +
`O_NOFOLLOW`, mas isso descreve somente o backend POSIX, não contrato FatFs.
`list_page` retorna nomes ordenados por
bytes e pagina por cursor, omitindo symlinks/special. A listagem tem **duas
etapas**: primeiro enumera e seleciona a página (nome + tipo, sem abrir nada),
depois abre e mede **somente** as entradas regulares efetivamente emitidas
(`≤ page_capacity`), uma de cada vez, com `size` vindo de `stat_open_file`
(fstat do handle aberto) — nunca de cache de `readdir`/`stat` de path nem de
mtime; diretório fica com `size = 0`. Candidatos fora da página não custam
open/fstat e não podem abortá-la. Se o open/fstat falharem, ou o tipo mudar, ou
a identidade de objeto observada divergir da listada (quando o backend fornece
`identity_object`), a página falha fechada com o status tipado
(`not_found`/`io_error`), não publica nada e fecha todos os handles que abriu.
Ponte de tamanho (NEG-FAT-17): o adapter expõe
`fat::size_from_stat_bits(raw, width32, out)`, que reinterpreta o padrão de 32
bits de `st_size` (sem sinal) e cobre todo o domínio `FSIZE_t`
`0..0xFFFFFFFF` — a metade assinada `0x80000000..0xFFFFFFFF` é tamanho válido,
não erro. Com ABI de 32 bits qualquer padrão é aceito; numa ABI mais larga
(host) só `0..0xFFFFFFFF` é aceito e negativos/valores acima são recusados. O
FS puro recebe `uint64_t` e **nunca** converte negativos. Evidência do probe
focado (sem `idf.py build`): com as flags reais de `vfs_fat.c` do
`build/compile_commands.json` e `riscv32-esp-elf-g++` 15.2.0,
`static_assert(sizeof(off_t)==4)`, `sizeof(st_size)==4`,
`is_signed<st_size>` e `sizeof(uint32_t)==4` compilam (`-fsyntax-only`, exit 0)
e o controle de 8 bytes falha; o `FSIZE_t` do FatFs é `DWORD`
(`FF_FS_EXFAT 0`). O adapter mantém `static_assert` equivalente sob
`ESP_PLATFORM`, então um build futuro com ABI diferente falha em vez de
converter errado. Não há teto de 2 GiB: o máximo FAT32 é 4 GiB−1. `download` verifica o
handle aberto e transmite por buffer caller-owned. `test_portal_fs.cpp` usa um
filesystem POSIX temporário e regressões de symlink/TOCTOU, paginação concorrente,
falhas de stream e fechamento, além de size por fstat, arquivo que desaparece
antes do open, fstat forçado a falhar e contagem de handles vivos; cobre também
a propriedade de duas etapas (página de 2 entradas faz exatamente 2 opens e 2
stats, candidato fora da página com open falhando não aborta a página, e página
só de diretórios faz zero opens). O download é exercitado com tamanhos
`0, 1, 511, 512, 513, INT32_MAX, 0x80000000, 0xFFFFFFFF` num fake sequencial
(sem seek, sem buffer proporcional): `bytes_sent`/total entregue iguais ao
tamanho do handle, `S=0` sem chamar o sink, EOF curto → `io_error`, `read` maior
que o buffer → `io_error` e falha do sink → `sink_error`. `create_directory`, `rename_no_replace`,
`remove_file` e `remove_empty_directory` também são operações puras via seam;
rename exige callback explicitamente no-clobber (o teste POSIX usa
`renameat2(RENAME_NOREPLACE)`). A validação de callbacks foi separada por
operações de leitura/escrita, permitindo o adapter read-only sem fornecer
callbacks mutadores. Os TUs do portal (policy, FS, names e adapter) são
marcados como `REQUIRED_COVERED` no `tools/coverage_scope_guard.py`, com paridade
da fixture em `test_coverage_scope_guard.py`; isso não foi executado como gate
global de cobertura nesta fase. Upload, batch, HTTP e UI não fazem parte deste
slice.

`cyberdeck_portal_fat::upload` (adapter) embrulha a transação pura no VFS FAT:
opera sob o `portal_grant` autorizado (`portal_grant_authorized`) e o **mesmo**
`s_operation_mutex` de `list_page`/`download`, com a checagem de mount; resolve o
diretório pai por componentes CP437, valida alvo e staging com `append_path`
(CP437/LFN/orçamento de path nos **dois** nomes) e mantém no máximo dois
descritores (DIR + staging) dentro do teto de cinco. A resolução do diretório pai abre cada componente em UTF-8 e deixa
`open_directory_at` converter para CP437 **uma única vez** (sem duplo encode em
`/café`), fecha todo handle intermediário em qualquer retorno antecipado
(guarda RAII, inclusive para caminhos malformados como `/a/b/..`) e mantém o
root emprestado. `open_parent` devolve o DIR resolvido, `create_exclusive` usa
`O_CREAT|O_EXCL` (no FatFs, `FA_CREATE_NEW` → `FR_EXIST`; `O_NOFOLLOW` não é
real no FAT) e **pula** qualquer candidato de staging cujo casefold FAT seja
igual ao do alvo (alvo `.upload.1.tmp`/`.UPLOAD.1.TMP` não publica sobre si
mesmo; apenas tenta o próximo nome, sem remover nada). `write`/`fsync` são
sequenciais,
`close_verified` lê o tamanho pelo `fstat` do **mesmo** handle (ponte de 32
bits), `publish_no_replace` é `rename()` direto — o `f_rename` do IDF 6.1
retorna `EEXIST` para outro objeto, o que o adapter mapeia para
`already_exists` e **nunca** faz `unlink` do alvo — e `remove` só apaga o
staging desta transação. O digest é fixado no adapter: no ESP,
`platform_digest_ops()` liga `mbedtls_md` (SHA-256 incremental, um contexto
serializado pelo mutex), libera o contexto também quando `setup`/`starts`
falham (`initialized = true` é atribuído imediatamente após `mbedtls_md_init` e
antes de `setup`/`starts`, condição de `bound_digest_reset`) e
`platform_digest_release()` é chamado ao fim de **todo** upload — inclusive
mismatch/erro que saem antes do `finish` —, então um contexto não fica retido
até o próximo `start`. O harness `tests/host/keymap/test_portal_fat_mbedtls.cpp` (alvo
`test_portal_fat_mbedtls`, no agregado `test`) compila o **branch ESP real** do
adapter com `-DESP_PLATFORM` contra o shim mínimo `mbedtls_shim/mbedtls/md.h` e
verifica init/free balanceados em sucesso, falha de `setup`, falha de `starts`,
info nula, falha de `update` com release antecipado, release duplo e reuso após
aborto. Os macros de probe são test-only e amarrados: definir
`CYBERDECK_PORTAL_FAT_ABI_HOST_PROBE` sem `CYBERDECK_HOST_TEST_ABI` gera
`#error`, e os `static_assert` de ABI continuam ativos nos builds de firmware
(sem `CYBERDECK_HOST_TEST_ABI`). O shim não entra em firmware. no host, o binário de teste precisa fornecer o mesmo
símbolo com SHA-256 real (o teste usa o primitivo NIST em `hash_shim`), nunca
um mock no firmware. `test_portal_fat` cobre upload com `--wrap=write`
(injeção de escrita curta/`ENOSPC`/`EIO`), staging colidente (`.upload.1.tmp`
de terceiro preservado), colisão de publicação com precheck escondido (prova o
`EEXIST` do rename direto, alvo intacto), digest mismatch, vazio, nome
CP437/UTF-8, orçamento de path, grant vazio/estrangeiro, diretório aninhado CP437 (`/café`), 40 rodadas de
caminhos malformados profundos sem esgotar descritores, alvo de staging exato e
com variação de caixa, release do digest em upload abortado e ausência de
leases sobrando. A semântica no-clobber do rename é emulada no shim POSIX porque o
host não tem `f_rename`; nenhuma prova de FatFs/cartão é alegada.

`cyberdeck_portal_upload.{h,cpp}` é a transação pura de upload do portal
(REQ-PORTAL-03/AC-03): recebe o corpo **sempre desde o offset 0**, sem
retomada, `Range`, `O_APPEND`, `lseek` ou `pread/pwrite` (o seam não tem
callbacks de seek/append/truncate), e escreve num arquivo de staging **novo e
exclusivo** no diretório pai do alvo (nunca no alvo). O tamanho declarado aceita
todo o domínio `FSIZE_t` `0..0xFFFFFFFF` (máximo FAT32 = 4 GiB−1; acima disso é
`invalid_size` antes de criar staging); o stream usa um buffer fixo do
chamador, então a memória não cresce com o tamanho. O seam `file_ops`
(`open_parent`, `create_exclusive`, `write`, `sync`, `close_verified`,
`publish_no_replace`, `remove`, handles opacos) é implementável pelo VFS FAT:
escrita curta/zero/maior, `sync` falho, tamanho verificado por `fstat` do
próprio handle divergente, fonte curta/longa e falha do sink falham fechado e
tipado, e a publicação `publish_no_replace` exige no-clobber atômico do backend
(FatFs deste IDF implementa por rename direto — o seam **não** promete
atomicidade contra queda/remoção física nem generaliza para outro filesystem).
Qualquer falha remove **somente** o staging criado por esta transação e nunca o
alvo; colisão de staging tenta um nome novo (limitado por
`k_max_temp_attempts`). O handle do diretório pai é liberado exatamente uma vez
em todos os caminhos pós-`open_parent` — sucesso, recusa de staging, falha de
fonte/escrita/sync/close/tamanho/publicação e precheck de alvo existente — e o
staging é removido antes desse fechamento. Digest do corpo (NEG-UP-DIG-01..06, aditivo a NEG-FAT-09): o upload recebe
`expected_sha256_hex` obrigatório do envelope autenticado — exatamente 64 hex
minúsculos, sem normalização (`parse_sha256_hex`) — e um seam `digest_ops`
(`start/update/finish`) injetado, sem criptografia implementada no módulo
(produção usa o hash portátil do projeto/mbedtls; o host usa um primitivo de
teste com vetores NIST). Ausente/vazio → `missing_digest`, malformado
(63/65/maiúsculas/espaços/`0x`/não-hex) → `invalid_digest`, ambos **antes** de
criar staging; o módulo recomputa SHA-256 incremental sobre exatamente os bytes
gravados (estado fixo, update por chunk, finish uma vez) e compara os 32 bytes
em tempo constante **antes** de `sync`/`close_verified`/`publish_no_replace`.
Mismatch, falha do primitivo (`digest_error`) ou divergência de tamanho removem
apenas o staging da transação, fecham o pai exatamente uma vez e não publicam;
o digest do cliente nunca é aceito sem recomputação. `0xFFFFFFFF` usa um dublê
de digest que conta bytes (SHA-256 real de 4 GiB não é orçamento de teste
unitário), enquanto vazio/`abc`/mesmo-tamanho-com-1-byte e chunks 1/`cap±1` usam
vetores SHA-256 reais. `test_portal_upload.cpp` cobre `0`, fronteiras de chunk
(`cap-1/cap/cap+1`), `INT32_MAX`, `0x80000000`, `0xFFFFFFFF` com fonte fake que
conta bytes (iterações ~4096 com buffer de 1 MiB, sem alocar memória
proporcional), colisão de staging, alvo pré-existente (precheck e colisão no
publish), fonte curta/longa, `read` maior que o buffer, erro de fonte, escrita
parcial/zero/maior, `ENOSPC`, falha de `sync`, falha de close, tamanho
verificado divergente, falha de `remove` (erro original preservado) e
`>0xFFFFFFFF` rejeitado antes de abrir o pai. Mutações: remover a checagem de
EOF curto e remover `put == got` fazem o alvo falhar; retirar o cleanup não
compila (`-Werror`); remover `close_parent` de `fail()` faz a regressão de
fechamento reportar `opens=1 closes=0` em cada caso pós-abertura; pular
`digest.update` e comparar só 8 dos 32 bytes fazem os testes de digest falhar
(o byte mutado é o último). Sem
adapter FAT/HTTP/UI/flash/cartão/hardware: a garantia física do rename e a
integração do handler continuam pendentes.

`cyberdeck_portal_handoff.{h,cpp}` é a máquina pura do handoff do portal
(NEG-HANDOFF-01..12, REQ-PORTAL-06/09): API interna (sem rota/serial/UI) com
portas injetadas estreitas e ordem canônica fixa — input fence → serial stop →
HTTP fase 1 (close normal admission) → HTTP fase 2 (stop verificado) → OTA
quiesce → image/music/cat/completion quiesce → survey export quiesce (worker
`wifi_survey_io`/`persist_document`, escritor SD real) → audit save/drain →
audit quiesce → SSH → time-sync → Wi-Fi B1 predrain (gate ainda OPEN) →
event_log quiesce (depois de todos os owners) → `begin_close` (owner único) →
drain → recheck (mount/persistence_failed/fence/epoch/network). `request()`
é **não bloqueante** e o módulo **não cria nem junta thread**: faz CAS
`idle→running`, valida budget/portas/overflow, amostra o clock uma vez e chama a
porta injetada `launch(context, entry, arg)` (`launch_result::scheduled|failed`);
nenhuma porta de owner roda na thread chamadora e não há espera por join. Uma
falha de launch é terminal (`failed_step()=="launch"`, `request_result::
launch_failed`) e não toca porta alguma; um launcher defeituoso que invoque o
entry depois é ignorado (estado já terminal) e um entry duplicado também
(claim atômico único). O adapter ESP com stack explícita/task própria é
dependência do wiring; aqui o worker é do chamador (o teste host usa
`std::thread` e faz o join). Dono/limpeza: `orchestrator`, `ports` e
`ports::context` precisam viver até o estado terminal, e o join (nunca no
destrutor, nunca na task LVGL) é do dono de lifecycle. Cada porta recebe o
**mesmo deadline monotônico global** (`remaining`, nunca budget por passo);
uma amostra de `now_us` que regride — inclusive para antes de `begin` — falha
terminal (`failed_step()=="clock"`) antes do próximo passo, sem nunca ampliar a
janela; `begin+budget` que estouraria `uint64` é rejeitado antes de tocar
qualquer porta. Um passo após o deadline não é chamado e qualquer
falha/timeout/`busy` encerra imediatamente em `FAILED_CLOSED`, com o nome do
passo preservado. A primeira chamada executa exatamente uma sequência; chamadas
repetidas/concorrentes devolvem `already_active`/`terminal_failed` sem chamar
portas. O estado final é `READY_TO_GRANT` ou `FAILED_CLOSED`: a máquina **não**
emite grant, não abre listener/ACTIVE, não reabre HTTP/SD, não reinicia nem para
o rádio. O fence de input é uma porta (o modal físico continua sendo
despachado). `test_portal_handoff.cpp` cobre ordem canônica com uma chamada por
passo, posição de `survey_export_quiesce` entre `completion_quiesce` e
`audit_save_drain`, porta obrigatória ausente (inclusive `launch`), launcher
recusado sem I/O e entry tardio ignorado, schedule bem-sucedido, entry
duplicado, retorno de `request()` com a porta bloqueada e callback comprovadamente
fora da thread chamadora, join feito pelo dono, falha em cada passo (terminal +
sem passos seguintes), deadline global (passo seguinte não chamado; budget
0/overflow → `invalid_argument` sem I/O), clock regressivo terminal em três
formas (depois de `begin`, relativo à amostra anterior e antes de `begin`) sem
ampliar o budget, chamada concorrente/repetida com barreira (sem duplicar
passos) e falhas de `begin_close`/drain/recheck sem reopen/grant. As portas
existem como passos explícitos; o adapter real de cada uma pertence ao wiring
futuro. Nada de ACTIVE/grant/hardware neste slice.

`cyberdeck_portal_launch_rtos.h` + `cyberdeck_portal_launch_adapter.{h,cpp}` +
`cyberdeck_portal_launch_esp.{h,cpp}` implementam o adapter de `ports.launch`
(NEG-LAUNCH-ESP-01..11). A lógica é host-testável atrás do seam `rtos_ops`
(semáforo binário de conclusão, `task_create`, `self_delete`, relatório de stack
high-water, clock monotônico); `task_launcher::launch` cria `done` **antes** da
task, passa stack `k_stack_bytes` (8192 B) e prioridade `k_priority` (3)
explícitas, copia o pedido num contexto estável e retorna `scheduled` sem esperar
o worker nem chamar portas; falha de `task_create` devolve `failed` e libera
síncrono semáforo/contexto/handle (nenhum órfão). O worker executa `entry(arg)`
no máximo uma vez (gate atômico de uso único), reporta o high-water, dá `done` e
só então faz `self_delete` (`vTaskDelete(nullptr)`); o seam não expõe
delete-por-handle, logo o adapter nunca deleta task alheia. `join(deadline_us)`
usa o deadline **absoluto** do handoff (nunca janela própria): sucesso invalida o
handle sem lê-lo e libera uma única vez; timeout/quarentena retêm `done`,
contexto e handle para um join posterior consumir um `done` tardio, e
`cancel_start()` desarma um worker que ainda não entrou (thread do entry e
`done` tardio continuam seguros). `launch` amostra `now_us` **antes** de criar o
worker e guarda a baseline monotônica: um join com `now` abaixo dela (regressão
entre launch e o primeiro join) ou abaixo da amostra anterior devolve
`clock_invalid` com zero take e zero free, em quarentena sticky. As consultas
`joined/quarantined/holds_request/task_handle` são leituras lock-free (não
bloqueiam atrás de um join em andamento) e apenas diagnóstico; o handle
publicado no `launch` pode ficar obsoleto depois de `done` e nunca é lido,
comparado ou liberado por ninguém. Não há join no destrutor nem detach: o dono de
lifecycle junta fora da LVGL depois do estado terminal. `cyberdeck_portal_launch_esp.cpp`
é o TU fino `#ifdef ESP_PLATFORM` (xSemaphoreCreateBinary/xSemaphoreTake/
xTaskCreate/vTaskDelete/esp_timer_get_time) allowlisted no coverage guard.
`test_portal_launch_adapter.cpp` cobre falha de criação observável com limpeza e
stack/prioridade explícitas, launch assíncrono com entry exatamente uma vez
fora da thread chamadora, `done` precoce, thunk duplicado (token binário),
retenção até `done`, timeout por deadline absoluto com quarentena e zero
`vTaskDelete`, cancelamento de worker tardio, consumo do `done` tardio, join
idempotente/serializado, clock regressivo terminal e o uso do adapter como
`ports.launch` no handoff real (sem tocar owners, grant, listener ou ACTIVE).
Nada de wiring, UI, grant/ACTIVE ou reboot nesta fatia.

`cyberdeck_portal_names.{h,cpp}` implementa a camada pura CP437↔UTF-8 para
componentes e paths absolutos, fold de case compatível com CP437 FatFs,
rejeição de bytes/caracteres inválidos e limite de LFN pós-conversão. O orçamento
do path VFS é derivado de `tmp_path_buf[FILENAME_MAX+3]`: no build atual do IDF
6.1, `FILENAME_MAX=1024`, prefixo FatFs `0:` (2 bytes) e NUL (1 byte), logo
1024 bytes para o path VFS-relativo, barra inicial incluída. Isso não é quota de
produto nem usa `FILENAME_MAX` da libc host. `test_portal_names.cpp` cobre
round-trip exaustivo de bytes CP437 válidos, conversão não representável,
alias ASCII 8.3 (sem provar fallback LFN→SFN), casefold e fronteiras/budget
derivados. As sobrecargas `component_to_cp437(utf8, char*, capacity, length)` e
`fold_component(oem, char*, capacity, length)` escrevem em buffer do chamador
sem alocar e são usadas pela admissão do multi-delete;
`k_max_component_bytes`/`k_max_folded_bytes` derivam de
`k_fat_path_limits.max_lfn_units` (255), não de uma cota de produto. O fold de µ usa o
representante retornado pelo FatFs; a verificação independente encontrou
equivalência das classes case-insensitive sobre nomes CP437 representáveis.
Ainda falta provar conversão/alias no VFS FatFs real; esta camada não executa I/O.

`cyberdeck_portal_fat.{h,cpp}` integra apenas LIST/DOWNLOAD ao `/sdcard` já
montado: cada entrada recebe um `cyberdeck_sd_io::portal_grant` (opaco,
move-only), exige `cyberdeck_sd_io::portal_grant_authorized()` — o grant tem de
ter sido emitido pelo coordenador vinculado em `bind_global` — e adquire uma
`portal_operation` por chamada, operando com o coordenador em CLOSED pós-drain.
Grant vazio, liberado/revogado ou **válido de outra instância** é recusado com
`resource_error`, sem chamada ao VFS e sem adquirir operação no coordenador
estrangeiro; sem coordenador vinculado no processo toda entrada é recusada
(fail-closed). Verifica `bsp_sdcard_get_handle()` não nulo,
serializa operações do portal e limita a cinco descritores abertos. Paths são
confinados lexicalmente sob o mount e cada nome/path é convertido/validado em
CP437 e contra o budget antes de chamada VFS. Diretórios usam `opendir`/
`readdir`/`stat`; downloads fazem `stat` de tipo **antes** do `open` (o FatFs
responde `ENOENT` para `open` de diretório, então sem o pré-`stat` o erro
viraria `not_found`) e confirmam tipo/tamanho por `fstat` do handle. O
FatFs do projeto não tem symlinks; este adapter não usa nem promete `*at`,
`O_NOFOLLOW` ou `O_DIRECTORY` e não oferece garantia genérica contra corrida de
path. A listagem usa o mesmo caminho de tamanho: abre cada arquivo e lê o
`size` por `fstat` do handle (`stat_open_file`), com no máximo um descritor
extra além do DIR, dentro do orçamento de cinco; falha de open/fstat vira
status tipado sem publicar página e sem vazar descritor. `test_portal_fat.cpp`
compila o adapter real com BSP falso, wrappers VFS
(agora também `--wrap=fstat`)
para um sandbox POSIX temporário, e testa grant vazio/estrangeiro sem chamada
VFS, mount, lista CP437, download, pré-`stat` de tipo, erros e caminhos;
`portal_grant_authorized` é exercitado com um grant realmente válido de outro
coordenador (recusa por identidade, `release()` imediato do grant estrangeiro e
revogação sem espera) e num processo filho sem coordenador vinculado
(fail-closed); cobre ainda `size` de arquivo via handle, nome CP437/case,
seis arquivos sob o limite de cinco descritores, arquivo listado que desaparece
antes do open (`not_found`, página vazia), `fstat` falhando (`io_error`, sem
handle vazado), opens limitados às entradas emitidas por página (2 arquivos → 2
opens; página só de diretórios → 0 opens), candidato fora da página que falha no
open sem abortá-la, `entry.size` igual ao padrão de 32 bits injetado (0,
`INT32_MAX`, `0x80000000`, `0xFFFFFFFF`) e valor fora do domínio
(`0x100000000`, só host 64-bit) → `io_error`/página vazia. A ponte pura
`size_from_stat_bits` é testada nos oito padrões de fronteira, nas formas
sign-estendidas da mesma metade, na recusa de negativos/`>0xFFFFFFFF` na ABI
larga e na bijeção com `uint64_t`; wrappers host não provam semântica específica
do FatFs.
Sem escritores, montagem, operação no cartão, HTTP, UI ou hardware.

`cyberdeck_portal_mdelete.{h,cpp}` é a seleção/multi-delete pura (sem I/O
próprio e **sem alocação dinâmica**): o chamador fornece `storage{slots, order,
capacity}` — o limite de itens é decisão do chamador, não uma cota escondida no
módulo (`capacity()` expõe o valor; não há constante de “máximo de itens”).
Cada `item` usa buffers fixos derivados do limite LFN do FatFs
(`names::k_max_component_bytes` e `k_max_folded_bytes`), então admissão e
execução não alocam. `selection` acumula páginas de **um** diretório, converte
cada nome para CP437 e deduplica por casefold via índice `order` ordenado
(busca binária O(log n); inserção desloca o array, limitada pela capacidade do
chamador — a inserção usa apenas o prefixo já ordenado e só depois avança
`count_`, invariante coberta por regressão de capacidade cheia em ordem
inversa). `add_page` valida e **estagia a página inteira** antes de tocar a
seleção: nome/homônimo inválido ou falta de slots retornam erro tipado
(`invalid_name`/`invalid_selection`/`resource_error`) sem admitir nenhum item
daquela página e sem chamar `revalidate`/`remove`. O token de identidade é
`{nome CP437 canônico, casefold, tipo, tamanho, geração do diretório}` — nunca
inode/device/mtime (FatFs não os fornece como identidade; mtime não é
requisito). `page_entry.size` já pode vir da listagem, que agora o obtém por `fstat` do
handle aberto (`cyberdeck_portal_fs::list_page`); a **revalidação** do adapter
por handle aberto antes de cada delete continua **pendente** e pertence ao
slice de escrita (B-2/FAT-ID-02) — este recorte só garante que a listagem
fornece tipo/tamanho, sem declarar revalidação implementada. Sessão é
obrigatória: `callbacks::session_id` e `callbacks::session_valid` precisam
existir (`invalid_state` se ausentes), `begin` recusa identidade `0` ou morta
(`unauthenticated`), e `add_page`/`confirm`/`execute` recebem o id na chamada —
sessão estranha recebe `unauthenticated` sem alterar a seleção nem consumir a
confirmação de S1; revogação/rotação invalida (`stale`, zero remoções) e é
rechecada **antes de cada item** e imediatamente antes de cada `remove`, então
uma sessão revogada no meio do lote para antes da próxima remoção. Nos caminhos
de lote inválido/estale o `execute` escreve **todos** os slots do buffer de
resultados do chamador como `not_attempted` (nunca depende de valor residual). Uma
única `confirm()` autoriza uma única `execute()`. `execute` recebe um buffer de
resultados do chamador (buffer curto é recusado antes de remover qualquer item)
e a recusa `busy` é **só reentrância por instância**: NEG-FAT-16 (um writer
global para todas as seleções, sessões e demais mutações do portal) **não** é
fornecido por esta classe e depende do lock do servidor na integração. Antes de
cada item o manager reconsulta `generation` e aplica `revalidate`; qualquer
mutação via portal (inclusive rename do diretório pai) deve ser sinalizada por
`notify_namespace_mutation()` e invalida a seleção inteira (`stale`, itens
`not_attempted`, nada apagado). Divergência de identidade no item para o lote
com `stale` para esse item e `not_attempted` para o resto; erro de `remove`
(incl. `media_error`) para o lote com `failed` no item e resto
`not_attempted`, sem retry. Não há exclusão recursiva nem operações de
diretório. `test_portal_mdelete.cpp` cobre seleção entre páginas (case/CP437),
páginas inválidas, autenticação/sessão obrigatória, confirmação única,
invalidação por geração/notify, item substituído (geração igual) intocado,
stop no primeiro erro, `media_error`, reentrância com barreira, capacidade
injetada pelo chamador com página mista recusada atomicamente e sem
`revalidate`/`remove` (MDEL-09), sessão estranha sem consumo da confirmação,
revogação/rotação e identidade zero (MDEL-10). Mutações testadas: inserção no índice fora do prefixo ordenado (heap overflow
detectado por ASan), aceitar acima da capacidade (corrompe/falha), inserir
parcialmente a página que estourou,
remover `revalidate`, ignorar `generation`, remover o single-flight de
instância, aceitar sessão `0` e remover a comparação de sessão fazem o alvo
falhar. Residual declarado: troca física do cartão sem erro observável não é
detectável por esta camada (NEG-MDEL-08, documental).

## Gate de clique sintético e drain serial (portal/D2)

`components/cyberdeck/include/apps/portal/cyberdeck_portal_click_gate.h` e
`src/apps/portal/cyberdeck_portal_click_gate.cpp` implementam o gate dos cliques
SINTÉTICOS (`ui.tap`/`ui.click`): cada clique reserva um ticket com id monotônico
(`schedule`, cap `k_max_tickets`), o callback re-checa fence/ticket sob o mutex,
incrementa in-flight e só então chama `lv_obj_send_event` fora do lock; `exit`
decrementa e sinaliza `wait_ops::signal`. `arm`/`quiesce` publicam o fence sticky
(`try_to_lock`, 0-wait) e o timeout é sticky; `pause`/`prove_clean`/`resume`
usam geração de atividade + época da pausa para provar limpeza (proof não
forjável); `quarantine` é fail-closed para teardown. `pending_jobs` é atômico e
conta o job do enfileiramento até o free (zumbi incluído).

`in_flight()`/`active_tickets()` são **bounded**: contadores atômicos
(`in_flight_`, `active_`) lidos sem o mutex, porque o drain roda sob deadline e
seis call sites do injector os consultam com o display lock tomado
(`:302` status do teardown, `:320` `wait_in_flight_drained`, `:383` pause,
`:436` quiesce, `:454`/`:460` resume). Invariante verificada: o incremento
(reserva/claim) é publicado **antes** da checagem final do fence sticky e
desfeito sob o mutex quando ela nega, então um leitor nunca vê 0 para um
ticket/callback que ainda pode executar (sem falso ACK) — e nunca espera o
mutex. Toda escrita dos contadores ocorre com o mutex em mãos (exclusividade
das composições com `tickets_`/geração). `last_schedule_error()` também é
**bounded e lock-free**: o erro do último `schedule` é um
`std::atomic<schedule_error>` (`last_error_`, default `none`) escrito com
`store(relaxed)` em todos os pontos — inclusive no pre-check 0-wait de
`schedule`, que roda FORA do mutex — e lido com `load(relaxed)`; antes, a
escrita fora do mutex contra a leitura sob o mutex era data race real (TSan
exit 66) e uma espera de mutex no caminho com display lock
(`schedule_click`/`schedule_target`). Semântica externa preservada: inicial
`none`, valor do último resultado, e a deteccção `fenced`/`backpressure` dos
callers do injector. Getters que ainda tomam o mutex (`paused`, `fenced`,
`timed_out`, `quarantined`) estão fora desse caminho e permanecem como risco
adjacente.

`components/cyberdeck/src/platform/display/cyberdeck_serial_click_injector.cpp`
(ESP-only) mantém o registro bounded de jobs (`k_click_jobs` = cap do gate),
`cleanup_click_job` idempotente (remove delete cb → cancel → unregister/`-1` →
free) e os caminhos de stop/teardown (`teardown_click_jobs[_status]`,
`pause_for_serial_stop`, `quiesce_for_shutdown`, `resume_after_serial_start`).
**Invariante do registro (BLOCKER 18:26):** nenhum job entra em `lv_async_call`
sem slot registrado e contado; `register_click_job` devolve `bool` e, sem slot
livre (capacidade normal: o ticket do gate volta antes do unregister e zumbis
invalidados por delete seguem registrados), `schedule_click` recusa com
`result::backpressure` — cancela o ticket, libera o job uma vez e **não**
quarentena o gate (quarentena bloquearia `arm`/`resume` do stop serial para
sempre; ela fica reservada a ambiguidade real de teardown). O erro público não
muda: o bridge já mapeia `result::backpressure` para `internal` +
"click scheduling busy".
`drain_pending(budget_ms)` é **não destrutivo**: publica `fence_nowait`, nunca
cancela/invalida/libera, não pega display lock e faz ACK apenas com
`pending_jobs == in_flight == active_tickets == 0`. O deadline fica no domínio
`int64` do relógio monotônico e é conferido **antes e depois** de cada leitura;
`budget == 0`, base `<= 0`, relógio regressivo (`now < start`) e
`start + budget*1000` fora do domínio (`UINT32_MAX` ms cabe) falham fechado com
`timeout`, retendo jobs/UI para retry.

Testes: `test_portal_click_gate.cpp` (alvo `test_portal_click_gate`) cobre cap,
fence/arm, pausa/época, proof e — sob a macro de teste
`CYBERDECK_PORTAL_CLICK_GATE_HOST_LOCK_HOOK` (ausente em produção) — leitura
bounded com `mutex_` retido por outro thread, ticket sem job visível como
active-only e claim publicado antes da decisão final, e `last_schedule_error()`
concorrente com `schedule` (writer/reader) provando que o erro é lock-free e
consistente (o gate do race é o TSan; o probe de antes/depois está registrado na
nota do coder: antigo = exit 66, atual = 0). Harnesses
`click_injector_harness` (64 checks) e `click_injector_drain_harness` (16 casos,
cada um em processo novo com ASan/UBSan e `test-tsan`) cobrem queue/zumbi/
in-flight/retry, `tiny_budget`, `negative_clock[_empty]`, `wrap_clock`,
`max_budget`, `contention`, `teardown`, `normal_stop` e
`registry_full[_recover]` (registry saturado recusa sem enfileirar, drain só
ACKa apos o consumo real e um slot livre volta ao normal). O relógio falso do shim
(`click_injector_harness/shim/esp_timer.h`) é atômico para não ser a única race
sob TSan.

## W-runner: stop/retry e start/rollback do Wi-Fi (slices 1-2)

`components/cyberdeck/include/apps/wifi/cyberdeck_wifi_stop_runner.h` e
`src/apps/wifi/cyberdeck_wifi_stop_runner.cpp` contêm a orquestração do
stop/retry extraída de `wifi_mgr_stop`; `cyberdeck_wifi_start_runner.{h,cpp}`
contém start/rollback (TUs puros C++17, host-testáveis, sem
ESP/FreeRTOS/LVGL). `cyberdeck_wifi_lifecycle::lifecycle` continua a **única**
máquina de fases: o runner só dirige `begin_stop`/`on_scan_lock`/`on_join`/
`on_quiesce`/`finish_stop` e `begin_start`/`on_resume`/rollback; usa `current_pending()` para decidir o passo
pendente (inclusive pular join/quiesce já provados num retry pós-ACK). Portas
(21, todas tipadas): dono único (`try_enter`/`leave` na mesma flag
`lifecycle_busy`), relógio, `invalidate` (token/geração/flags),
`scan_lock(ms)`/`invalidate_scan_state`, `stop_timers`/`scan_stop`,
`unregister_handlers`, `join_event(ms)`/`join_net(ms)`, `quiesce_listeners(ms)`,
`wipe_sensitive`, cinco portas de teardown observado
(`{confirmed, benign_absent, error}` com allowlist explícita no adapter:
`ESP_ERR_WIFI_NOT_STARTED`, `ESP_ERR_WIFI_NOT_INIT`, `ESP_ERR_NOT_FOUND` no
unregister e `ESP_ERR_INVALID_STATE` no event loop; `esp_netif_destroy` é void
nesta IDF e a chamada é a própria confirmação), `delete_timers(ms)`,
`release_queue_and_mutexes` e `teardown_coordinators`. O runner falha fechado:
orçamento 0 não chama porta alguma, lock de scan usa `min(k_scan_lock_cap_ms,
saldo)`, delete de timers sem saldo/confirmação retorna `timeout` retendo tudo,
erro de teardown/wipe retorna `invalid_state`, e `stopped` só vem de
`finish_stop()` depois de tudo confirmado. `wifi_mgr_stop` e `wifi_mgr_start`
montam as portas uma vez e chamam cada runner uma vez; `rollback_start` foi
absorvido pelo runner, sem sequência duplicada no manager. Extensão mínima no
seam: `begin_stop` em `stopping` com
`pending::none` re-arma o deadline e devolve `start` (retry de teardown depois do
ACK) e, com `mark_stop_aborted()` registrado (runner saiu SEM finish, ex.:
unregister falhou antes do quiesce), devolve `retry_join`/`retry_quiesce`
conforme `pending_`; sem esse flag um stop ATIVO continua `invalid` (nunca dois
stops concorrentes). O flag é limpo ao consumir o retry, em `finish_stop`, em
`begin_start` e no início de um stop novo; `finish_stop` segue fail-closed com
pendência/scan retido. Os 167 checks do seam seguem verdes.

Limitação declarada (B5) no header do stop runner e, para start/rollback, a
limitação análoga está em `cyberdeck_wifi_start_runner.h`, `docs/WIFI.md` e
`docs/ARCHITECTURE.pt-BR.md`; os contratos
`test_wifi_stop_runner_contract.py` e `test_wifi_start_runner_contract.py`
verificam bindings únicos e ausência de sequência duplicada. Harness
`test_wifi_stop_runner` (310 checks) e `test_wifi_start_runner` (365 checks)
rodam cada TU real com o seam real e portas falsas (ordem golden, saldo,
quarentena/retry explícito, falhas observadas e ausência de publicação falsa).

## Hash/upload do lado do navegador (portal)

`web/portal/portal_hash.mjs` calcula SHA-256 incremental no navegador sobre um
`File` usando `File.slice()` em chunks fixos (`DEFAULT_CHUNK_BYTES`, 4 MiB),
com estado de hash fixo (memória O(chunk), não O(arquivo)), `yield` entre
chunks para a UI, `AbortSignal` observado antes de cada leitura e retorno de
exatamente 64 hex minúsculos. `validate_file_size` aceita `0..0xFFFFFFFF`
inteiro seguro (`Number.isSafeInteger`) e recusa acima/`NaN`/fração/negativo
antes de qualquer leitura — não há teto de 2 GiB. `web/portal/portal_upload.mjs`
pré-hasheia, aborta sem `POST` se o sinal já estiver cancelado e envia
`fetch(url, { method:'POST', body: file, headers: { [EXPECTED_HASH_HEADER]:
digest } })` sem `Content-Length` manual, sem `Range`/retomada, sem
`ReadableStream`/chunked: o browser calcula o framing do `File`. O hash do
cliente é apenas expectativa; o servidor recomputa antes de publicar (fora deste
slice). Nada disso usa Web Crypto, CDN, WASM ou import remoto.

A dependência é vendorizada em `web/portal/vendor/noble-hashes/` a partir do
tarball oficial `@noble/hashes` 2.4.0 (MIT): apenas o subconjunto ESM mínimo de
SHA-256 (`sha2.js`, `_md.js`, `_u64.js`, `utils.js`) com imports relativos
preservados, mais `LICENSE` e `PROVENANCE.txt` com URL, integridade
`sha512-...` do registry, sha256 do tarball e sha256 de cada arquivo. Nenhum
arquivo do pacote foi modificado e nada é servido por CDN.

Testes host determinísticos em `tests/host/js/portal_hash.test.mjs` (Node 26
ephemeral, não commitado): vetores SHA-256 conhecidos (vazio, `abc`, NIST de 56
bytes) e com chunk 1; fronteiras de chunk (0/1/3/4/5/13) com contagem de
`slice` e limite de uma chunk por leitura (arquivo fake lança se pedir mais);
mesmo tamanho com 1 byte alterado gerando digest diferente; domínio
`0..0xFFFFFFFF` aceito e `0x100000000` recusado **sem leitura**; execução em
processo filho com `globalThis.crypto` removido (prova que não depende de Web
Crypto); cancelamento durante o pré-hash (sem `POST` e sem novas leituras);
arquivo inválido/leitura curta tipados; upload com stub de `fetch` verificando
`body === file`, header com o hex minúsculo, ausência de `Content-Length`/
`Range`/`duplex` e nome de header configurável. Rodar com
`PORTAL_NODE=<node verificado> tests/host/js/run.sh` (faz `node --check` nos
módulos e `node --test`). Não há alvo global/CMake para JS: o runtime é
efêmero e o frontend ainda não é embarcado pelo servidor; nenhuma validação em
PC/celular real, `fetch(File)`/`Content-Length` real, 2 GiB/4 GiB−1, Worker ou
UI foi executada.

## Canal HTTP de comandos (LAN)

`components/cyberdeck/include/apps/control/cyberdeck_control_protocol.{h,cpp}` é
a camada pura (sem ESP-IDF/FreeRTOS/LVGL): nonce de uso único com TTL de 60 s,
hex canônico, comparação em tempo constante, construção/verificação da mensagem
`<nonce>\n<METHOD>\n<uri>\n<sha256(body)>`, validação UTF-8, normalização
CRLF→LF, plano de injeção (limite 1024 bytes e 32 linhas), escaping JSON e
mapeamento erro→status HTTP. `verify()` consome o nonce somente depois de o MAC
conferir, então um MAC inválido não queima o desafio do operador, mas uma
requisição autenticada sempre o consome (sem replay). As primitivas de digest e
MAC são injetadas: produção usa mbedtls; o teste host usa uma implementação
própria validada contra vetores NIST/RFC 4231, sem duplicar cripto de produção.

`components/cyberdeck/include/apps/control/cyberdeck_control_server.{h,cpp}` é
o adaptador de dispositivo: carrega/gera a chave dedicada em NVS
(`ctl_auth/key`, `esp_fill_random`), mantém a fila bounded de 4 comandos e a
task `ctl_input`, implementa os handlers `/control/challenge`,
`/control/type` e `/control/terminal` e expõe `serial_key()` **somente** para a
ponte USB (`control.key`). O handler HTTP autentica e enfileira; nunca injeta
teclado, nunca adquire o display lock e nunca executa shell. A task aplica o
texto em segmentos de 30 ms via `cyberdeck_keyboard_input` (mesma entrada de
`ui.type`) e recusa a injeção com a proteção de tela ativa. O terminal vem de
`cyberdeck_ui_term_dump` (2048 bytes, `truncated`) e o JSON é enviado em chunks
para não alocar um buffer grande na task HTTP.

`components/cyberdeck/include/platform/net/cyberdeck_local_peer.h` (header-only)
centraliza a allowlist de peer local (loopback, 10/8, 172.16/12, 192.168/16,
169.254/16, ULA e link-local IPv6, IPv4 mapeado) usada pelos handlers novos.
`screenshot_server.cpp` registra as quatro rotas na porta 80
(`max_uri_handlers = 8`, rollback por `httpd_stop`) e delega o ciclo de vida ao
serviço `cyberdeck.screenshot` (manifesto 1.1.1).

`components/cyberdeck/include/apps/control/cyberdeck_control_upload.{h,cpp}` é a
camada pura do transporte binário autenticado (`POST /control/upload`). Ele
existe porque `fs.write` da ponte USB limita o payload a 2048 bytes e não serve
para uma fixture BMP full-res (1280x720x24 + 54 = 2.764.854 B). O teto
`k_max_upload_bytes` é 3 MiB e fica abaixo de `cyberdeck_image::k_max_file_bytes`;
o nome é um basename ASCII `[A-Za-z0-9._-]` com extensão `.bmp` e limite
derivado de `k_max_name_bytes`, e o destino é fixo em `/sdcard/screenshots`
(visível como `/screenshots/<nome>`). A mensagem autenticada tem sete campos
(`cyberdeck-control-upload/v1`, nonce, método, URI, **basename de destino**,
tamanho declarado, SHA-256) e a capacidade `k_max_upload_message_bytes` é
calculada a partir de `k_upload_name_capacity` (128) mais os demais campos, com
`static_assert` ligando o limite do visualizador a esse teto; o `upload_handler`
passa a `authorize_upload` exatamente o mesmo basename que depois publica. O
corpo é lido em buffer fixo de 4096
bytes, o SHA-256 declarado é reconferido incrementalmente, e a publicação usa
temporário exclusivo `.upload.<sequência>.tmp` no mesmo diretório (`O_EXCL`,
`O_NOFOLLOW`), `fsync`/`close` com checagem de tamanho e publicação sem clobber
(`link`+`unlink` no host; no FATFS, `rename` apenas depois de observar o alvo
ausente). Em qualquer falha só o temporário possuído é removido.

O tempo total de cada transferência é limitado por `k_max_upload_duration_us`
(120 s) — orçamento **absoluto por request**, lido uma vez no início por uma
fonte de tempo injetada (`upload_clock`; a produção passa `esp_timer_get_time()`
por `upload_stream_now`, o host usa relógio falso) e comparado no topo de cada
iteração com `clock.now_us(...) - started_us >= k_max_upload_duration_us`.
Progresso (bytes parciais) **não** renova o prazo, então um peer que goteja
bytes antes de cada janela de recv não mantém a task HTTP, o lease WRITE e o
temporário ocupados; o teste não depende de wall clock. O orçamento de
`k_upload_max_consecutive_timeouts` (3) timeouts de recv consecutivos sem
progresso permanece como defesa secundária e o contador zera a cada chunk
positivo (TEST-UPLOAD-STREAM-11/S11-a..g; o teste antigo de -1 único foi
substituído por "um timeout seguido de progresso não aborta" + "três
consecutivos abortam"). O timeout continua saindo pelo mesmo
`error_reply(upload_error(status))`, com `Connection: close` e sem `201`.

| Arquivo | Símbolos/contrato | Papel |
| --- | --- | --- |
| `components/cyberdeck/include/apps/control/cyberdeck_control_protocol.h`, `src/apps/control/cyberdeck_control_protocol.cpp` | `k_key_bytes`, `k_max_text_bytes`, `k_max_lines`, `k_nonce_ttl_us`, `k_upload_domain`, `k_upload_uri`, `k_upload_method`, `k_upload_name_capacity`, `k_upload_message_bytes`, `k_max_upload_message_bytes`, `nonce_store`, `verify`, `verify_upload`, `build_message`, `build_upload_message`, `hex_*`, `constant_time_equal`, `valid_utf8`, `plan_text`, `json_escape`, `format_terminal_json`, `error_code`, `http_status` | Protocolo puro do canal; mensagem de upload com domínio separado e basename autenticado; nenhuma dependência de plataforma |
| `components/cyberdeck/include/apps/control/cyberdeck_control_upload.h`, `src/apps/control/cyberdeck_control_upload.cpp` | `k_max_upload_bytes`, `k_upload_chunk_bytes`, `k_max_upload_duration_us`, `k_upload_max_consecutive_timeouts`, `upload_clock`, `validate_upload_name`, `parse_upload_size`, `receive_upload`, `upload_files`, `upload_files_sink`, `format_upload_json` | Streaming/digest/prazo absoluto/publicação sem sobrescrita, com sink e clock injetáveis |
| `components/cyberdeck/include/apps/control/cyberdeck_control_server.h`, `src/apps/control/cyberdeck_control_server.cpp` | `start`, `stop`, `ready`, `serial_key`, `challenge_handler`, `type_handler`, `terminal_handler`, `upload_handler`, `k_input_queue_depth`, `k_terminal_max_bytes` | Chave NVS, fila/task de injeção, handler de upload e handlers HTTP |
| `components/cyberdeck/include/platform/net/cyberdeck_local_peer.h` | `ipv4_local`, `socket_is_local_peer` | Allowlist de peer local compartilhada |
| `tools/cyberdeck_http_cli.py` | `provision`, `read_key`, `write_key`, `signed_headers`, `upload_signed_headers`, `upload_name_problem`, `session.challenge/type/terminal/upload` | Cliente host: provisionamento USB, `type`, `terminal`, `status`, `upload` |
| `tests/host/keymap/test_control_protocol.cpp` | TEST-CONTROL-PROTOCOL | Comportamento: vetores cripto, nonce/replay/expiração, MAC/corpo/URI/método, UTF-8, plano de texto, JSON |
| `tests/host/keymap/test_control_upload_protocol.cpp` | TEST-UPLOAD-AUTH/STREAM/INTEG/PATH | Comportamento: mensagem/domínio, nonce, nome/tamanho, digest incremental, falhas e ownership do temporário |
| `tests/host/keymap/test_control_http_contract.py` | TEST-CONTROL-HTTP | Contrato estrutural: rotas, guards, fila, ausência de execução no handler, chave só por USB, wiring/CMake/cobertura/docs |
| `tests/host/keymap/test_control_upload_contract.py` | TEST-UPLOAD-ROUTE/REG | Contrato estrutural: orçamento de rotas derivado, ordem auth→arquivo, single-flight, lease SD, buffer fixo, publicação sem clobber, CLI/docs |
| `tests/host/keymap/test_control_cli.py` | TEST-CONTROL-CLI / TEST-UPLOAD-CLI | Assinatura do cliente, limites, regras do arquivo de chave, upload local/assinado |

Operação: provisione uma vez com o monitor fechado
(`python3 tools/cyberdeck_http_cli.py --port /dev/ttyACM0 provision`), abra o
`idf.py monitor` e use `type`/`terminal` pela LAN. O `202 Accepted` significa
apenas despacho enfileirado; o efeito deve ser confirmado com `terminal` (ou
visualmente). Para enviar uma fixture BMP grande sem a ponte USB, use
`python3 tools/cyberdeck_http_cli.py --host IP_DO_DISPOSITIVO upload fixture.bmp`
(nome de destino opcional com `--name`); a resposta inclui o caminho
`/screenshots/<nome>` e o comando `image` sugerido. Roteiro manual em
`tests/manual/http-control-validation.pt-BR.md`. HTTP não oferece
confidencialidade — o HMAC autentica a origem lógica, não cifra o texto nem o
corpo — e o filtro de peer não identifica o usuário; usar apenas em LAN
confiável.

Entrega confirmada: no LVGL 9.6 cada `lv_async_call` vira um timer próprio e
submissões concorrentes podem inverter texto e Enter, concatenando comandos
(`lspwd`). Por isso `dispatcher::submit` aceita `report`, `process_async` sinaliza
um semáforo binário depois de o handler rodar e `wait_delivered(timeout)`
confirma o consumo. O worker HTTP (`inject_event`) e a injeção da ponte
(`inject_confirmed` em `cyberdeck_serial_bridge.cpp`) submetem com
`cyberdeck_keyboard_submit_reporting` e esperam cada evento antes do próximo; um
timeout aborta o trabalho sem reenviar (reenviar duplicaria o comando). Com isso
a fila de 4 comandos aplica um comando por vez e uma rajada além da fila recebe
`429 busy` em vez de corromper a linha.

Rastreabilidade:

| Requisito | Aceite | Teste |
| --- | --- | --- |
| REQ-CTL-HTTP-01 (rotas/métodos/peer/rollback) | AC-CTL-HTTP-03 | `test_control_http_contract.py` + validação no Tab5 |
| REQ-CTL-HTTP-02 (chave dedicada por USB, sem reuso da OTA) | AC-CTL-HTTP-03 | `test_control_http_contract.py`, `test_control_cli.py` |
| REQ-CTL-HTTP-03 (nonce/digest/MAC/uso único) | AC-CTL-HTTP-01 | `test_control_protocol.cpp`, `test_control_cli.py` |
| REQ-CTL-HTTP-04 (fila bounded, injeção na task, tela apagada) | AC-CTL-HTTP-03 | `test_control_http_contract.py` + validação no Tab5 |
| REQ-CTL-HTTP-05 (snapshot bounded e read-only) | AC-CTL-HTTP-01 | `test_control_protocol.cpp` (`format_terminal_json`) + `test_control_http_contract.py` |
| REQ-UPLOAD-01 (rota + autenticação com chave dedicada, nonce, domínio e basename autenticado) | AC-UPLOAD-01 | `test_control_upload_protocol.cpp`, `test_control_upload_contract.py`, `test_control_cli.py` |
| REQ-UPLOAD-02 (streaming limitado, buffer fixo, deadline absoluto por request, timeouts consecutivos, single-flight) | AC-UPLOAD-01 | `test_control_upload_protocol.cpp` (STREAM-01..11/S11-a..g), `test_control_upload_contract.py`, `test_control_http_contract.py` |
| REQ-UPLOAD-03 (integridade + publicação sem sobrescrita e cleanup) | AC-UPLOAD-01 | `test_control_upload_protocol.cpp` (sink real e injetado) |
| REQ-UPLOAD-04 (destino/nome confinados) | AC-UPLOAD-01 | `test_control_upload_protocol.cpp`, `test_control_upload_contract.py` |
| REQ-UPLOAD-05 (CLI, observabilidade e documentação) | AC-UPLOAD-01/02 | `test_control_cli.py`, `test_control_upload_contract.py` + validação futura no Tab5 |

## OTA via Wi-Fi

`partitions.csv` e `sdkconfig.defaults` reservam `otadata` e os slots
`factory`/`ota_0`/`ota_1` (4 MiB cada), com rollback do bootloader. A primeira
migracao do layout requer flash USB; `version.txt` fornece a versao da imagem.
O ensaio anterior de versão distinta avançou a imagem de `1.9.0` para `1.10.0`
sem mudar os manifestos de apps; ambas as versões históricas permanecem no
roteiro manual.
`components/cyberdeck/include/apps/ota/cyberdeck_ota.h` e
`src/apps/ota/cyberdeck_ota.cpp` implementam HTTP LAN na porta 8080,
challenge de uso unico, HMAC-SHA256 sobre nonce/hash/tamanho/modo/versao,
`POST /ota/prepare` sem payload para solicitar confirmacao fisica antes de
transmitir bytes no modo confirmado, e `POST /ota` para gravacao streaming.
Hash e projeto/versao embutidos sao validados antes da ativacao; `--silent`
mantem envio direto. O handler usa `OTA_WITH_SEQUENTIAL_WRITES` para apagar
setores durante a chegada dos chunks, reduzindo janelas contínuas de flash que
podem afetar o scanout DSI da PSRAM. O checkpoint OTA requer IP no novo boot em
ate 30 s. Owner para o portal (NEG-OWNER-OTA-01..03): `quiesce_for_portal(timeout_ms)`
(fase 1, chamado pelo orquestrador; nao exposto por HTTP/serial/UI) publica o
 fence `s_portal_fenced` **antes** de qualquer stop, faz os quatro
handlers (`challenge`/`prepare`/`status`/`upload`) recusarem novas admissoes
com 503 e conta handlers em voo (`handler_guard`/`s_active_handlers`). Se
`phase == receiving`/`activating` ou houver handler ativo, espera ate o
deadline **sem** setar `s_stopping` (upload/flash nunca sao cancelados) e
devolve `ESP_ERR_TIMEOUT`; `s_reboot_path_active` (ativacao/rollback) recusa com
`ESP_ERR_INVALID_STATE`. Sucesso exige `httpd_stop == ESP_OK`, `s_http ==
nullptr` e zero handlers; falha de stop vira `s_sticky_fault` sticky e
 `ESP_FAIL`. `start()` recusa depois do fence/sticky, inclusive sob
 `s_http_mutex` para impedir que um start já iniciado ultrapasse o quiesce.
 `s_portal_quiesce_verified` só recebe ACK após stop e zero handlers;
 `resume_after_portal()` exige esse ACK, SD normal OPEN sem grant/falha,
 listener ausente, zero handlers, nenhuma confirmação/upload pendente nem
 sticky/reboot em voo. Invalida nonces/approval antes de levantar o fence
 sob `s_http_mutex`; o dono do lifecycle precisa então chamar `start()`.
 A retomada ainda não está ligada ao portal,
e a falha de `httpd_stop` no rollback de registro parcial tambem marca o sticky
em vez de ser ignorada. `stop()` normal continua setando `s_stopping` para
abortar upload no caminho OFF, e `s_http` passou a ser protegido por
`s_http_mutex` em start/stop/quiesce. As quatro rotas permanecem iguais e a
politica de validacao/hash/versao nao mudou; `test_ota_contract.py` fixa fence,
ordem, tracking de handlers, ausencia de cancelamento no quiesce, sticky de
stop, recusa do start e o tracking de reboot/rollback.
`cyberdeck_system_apps.cpp` registra o servico de rede; `app_main.cpp` confirma
imagem `PENDING_VERIFY` somente depois do checkpoint normal. A ponte Serial-JTAG
`cyberdeck_serial_bridge.cpp` fornece `ota.key` exclusivamente por USB para
provisionamento local, nunca em rotas HTTP. `cyberdeck_ui.cpp` mostra versao,
tamanho e prefixo SHA-256 na confirmacao fisica bounded (Enter/Esc ou botoes),
depois estado de espera e progresso do upload; modo silencioso nao mostra modal.
O painel e `lv_btn`, entao herda o chrome do tema default em modo light (raio,
outline e sombra cinza com offset para baixo); `flatten_btn_chrome()` zera esses
canais no painel e nos botoes Confirmar/Cancelar, senao a sombra desenha uma
faixa clara na borda inferior. Os botoes tambem recebem `BUTTON` (#303030), o
mesmo cinza elevado dos controles do player, porque o tema os pintaria com
`bg_color_primary` (azul). `test_ota_contract.py` fixa o helper, o preenchimento
e as chamadas. `tools/update_firmware.py` faz provisionamento inicial por USB e envia o binario
pela LAN (`--silent`/`--confirm`); `test_ota_script.py` testa a autenticacao e
as permissoes de chave; `test_ota_contract.py` fixa os limites da integracao
ESP-IDF/Serial/LVGL. Ambos entram no agregado host. Procedimento
operacional em `AGENTS.md` e roteiro em `tests/manual/ota-validation.pt-BR.md`;
validar rollback/upload interrompido no Tab5, pois
teste host/contrato nao comprova a flash real. O adapter ESP-only consta da
allowlist explicita em `tools/coverage_scope_guard.py`. Em 06/11/2026, flash
inicial, OTA silenciosa com troca de slot, recusa de MAC inválido e cancelamento
injetado pela ponte foram observados no Tab5. Ensaio posterior confirmou
ativação em `ota_1` após toque físico do usuário no botão Confirmar, sem novas
piscadas relatadas; em seguida, atualização real `1.9.0`→`1.10.0` por
`--confirm` foi ativada em `ota_0`, `running_valid=true`, Wi-Fi e uptime estáveis.
O usuário reportou várias piscadas antes do modal nessa transferência; a causa
visual ainda não foi diagnosticada. Investigação encontrou `screen.status off`
pela proteção persistida de 1 min; o overlay próprio é preto. Na versão então
instalada, o OTA só criava o modal após receber/validar a imagem. Há duas
inicializações recentes de display nos logs, sem panic/reset reason; não se pode
atribuir causalidade. Não repetir OTA antes de coletar monitor serial com tela ativa e timeout desabilitado pelo
operador. Rollback provocado continua pendente (evidências no roteiro manual).
Em 06/11/2026 foi implementado o novo protocolo confirmado `/ota/prepare` →
aprovação física → `/ota`: cliente não transmite o binário antes de observar
`approved_upload`; `--silent` segue direto. Build ESP-IDF e testes host passaram,
e validação física foi concluída: flash USB para `factory`, metadados exibidos e
confirmados fisicamente, envio após aprovação e ativação `factory` → `ota_0`
(`running_valid=true`, `interrupted_boots=0`). Com `screen timeout 0`, o usuário
viu flashes rápidos alternando o progresso e tela azul-clara durante o upload;
fluxo concluiu sem panic, mas a falha visual persiste e sua causa é desconhecida.
Timeout original de 1 min restaurado. O ensaio com `OTA_WITH_SEQUENTIAL_WRITES`
foi realizado após autorização: o usuário confirmou piscadas azul/progresso
persistentes durante upload; a mitigação não resolveu. Não repetir OTA sem nova
autorização; rollback provocado continua pendente. O driver DSI
do IDF associa underrun de leitura da memória externa a tela azul, mas a captura
serial não registrou a mensagem do evento. A imagem de framebuffer está em
PSRAM; a causa é compatível, porém ainda não confirmada. Erase sequencial não
resolveu. Firmware 1.11.0 elevou somente a QoS de leitura do DW-GDMA memory
master; OTA física autorizada concluiu em `ota_0`, mas o usuário confirmou que a
piscada persistiu. Sem panic/underrun logado, checkpoint passou; a causa continua
aberta. Não repetir OTA sem nova autorização.
Nova tentativa 1.12.0: `sdkconfig.defaults` habilita
`CONFIG_LCD_DSI_ISR_CACHE_SAFE` (seleciona a ISR segura do DW-GDMA); o overlay
`components/esp_lvgl_port/src/lvgl9/esp_lvgl_port_disp.c` aloca contexto interno,
registra callback DSI em IRAM, sinaliza a conclusão por semáforo e libera o flush
LVGL na task solicitante, nunca na ISR com cache desligado. Falha ao registrar
callback devolve NULL e limpa display. `test_ble_integration_contract.py`
verifica os limites estruturais. Build e testes focados passaram, mas o agregado
host falhou no `test_time_sync_bin` (teardown de task, sem relação demonstrada
com DSI). OTA física 1.11.0→1.12.0 foi confirmada por toque no Tab5 e validou
`ota_1` (`0x820000`), checkpoint, Wi-Fi e `running_valid=true`, **porém o
usuário observou novamente piscadas azul/ciano durante o upload**. O caminho
cache-safe não resolveu o defeito visual; não repetir OTA sem nova investigação
e autorização. Evidências e SHA-256 em `tests/manual/ota-validation.pt-BR.md`.
Investigação subsequente sem novo upload: `cyberdeck_ui.cpp`
(`process_ota_confirmation`, timer 250 ms) atualiza o label mesmo sem mudança
de texto; o LVGL local invalida esse label e o driver DPI usa DMA2D para copiar
áreas ao framebuffer único em PSRAM, lido continuamente pelo DW-GDMA. Essa
concorrência é candidata, mas não comprovada: nenhum underrun apareceu no
monitor, e o vídeo anterior não sincroniza eventos de flash/UI. O roteiro
manual registra cálculo de banda, relato externo de flicker ciano e plano de
medição antes de qualquer outro upload.
Instrumentação preparada em 1.12.1 (estado anterior ao ensaio descrito abaixo):
`components/esp_lvgl_port/include/esp_lvgl_port_dsi_diag.h` e
`src/lvgl9/esp_lvgl_port_disp.c` registram contagem, tempo de flush completo,
maior latência e pixels copiados pelo caminho DSI parcial, sob lock curto e
somente durante upload; `cyberdeck_ota.cpp` agrega escritas/tempos de
`esp_ota_write`, deltas dos flushes e atualizações de UI em até 96 buckets de
1 s alocados no heap, sem log por chunk. Ao encerrar upload/validação grava
resumo serial `ota_diag` antes do reboot; não inclui payload, chave ou token.
Buckets de flush/UI são amostrados depois das escritas: são aproximação temporal,
não rastreio exato de cada transferência. O driver IDF limpa o bit de underrun
na ISR e não expõe contador público: `underruns=not_counted` é explícito, não
equivale a zero. `test_ota_contract.py` inspeciona os limites estruturais; o
manifesto `cyberdeck.ota` sobe para 1.0.1 e `version.txt` para 1.12.1.
O espelho do manifesto em `test_shell_help.cpp` e o parser
`test_shell_help_contract.py` aceitam versão própria explícita do serviço OTA,
mantendo a paridade do fixture e a validação semver em vez de fixar um único
literal para todos os serviços.
Build ESP-IDF 6.1, `make -C tests/host/keymap test` e `verify` passaram para
1.12.1. A escolha inicial de **somente código** foi substituída pela autorização
posterior para o ensaio físico registrado a seguir.
Ensaio posterior autorizado: USB flash 1.12.1 em factory com boot/IP válidos,
depois uma OTA física da mesma imagem para `ota_0` (`running_valid=true`,
checkpoint e uptime estáveis). `ota_diag` registrou 19,5 s, 777 writes com
2.629.104 bytes/zero falhas, 96 flushes DSI e 27 updates do modal; no recorte
após ~31% dos bytes ainda ocorreram 69 flushes/19 updates. Não há marca temporal
da piscada para afirmar que esses flushes ocorreram depois dela. Usuário confirmou
**azul/ciano antes do reboot**; cliente/monitor provaram reboot de ativação,
não interrupção do upload. Flush concluído significa cópia ao framebuffer,
não quadro entregue pelo scanout. Sem log de underrun e sem contador preciso,
a causa visual permanece indeterminada. Timeout de 1 min restaurado;
evidência detalhada no roteiro manual. Sem repetir OTA sem nova autorização.
Instrumento validado fisicamente em 1.12.2: overlay
`components/esp_lcd` compila os fontes originais do componente IDF 6.1 e uma
cópia local de `dsi/esp_lcd_panel_dpi.c`, com SHA-256 fixo da origem no CMake
para rejeitar versão não revisada; preserva também o `Kconfig` original para
manter `CONFIG_LCD_DSI_ISR_CACHE_SAFE` e verifica o hash do wiring CMake. O gate
de configuração roda apenas no processamento real do componente
(`NOT CMAKE_BUILD_EARLY_EXPANSION`): o IDF inclui todo CMakeLists numa expansão
antecipada, antes do Kconfig, onde `CONFIG_*` ainda não existe, e avaliar a
condição ali reprovava qualquer configure limpo (build do zero e CI).
**Não edita a instalação do IDF**. A ISR
conta o bit UNDERRUN antes de limpá-lo, e o callback DMA conta frames via
atômicos lock-free em memória interna/IRAM-safe. Header
`components/esp_lcd/include/esp_lcd_dpi_diagnostics.h` expõe snapshot
cumulativo; `cyberdeck_ota.cpp` calcula deltas durante a transferência e
registra por `sample_second`. `test_ota_contract.py` checa a ordem de captura
e o wiring. Mesmo DMA ativo não prova entrega de pixels ao painel; detalhes e
limites em `tests/manual/ota-validation.pt-BR.md`.
Build corrigido 1.12.2 passou com `CONFIG_LCD_DSI_ISR_CACHE_SAFE=y`,
`CONFIG_DW_GDMA_ISR_IRAM_SAFE=y` e objetos internos; `build.ninja` confirma
fonte local e `nm` põe ISR/callback/contadores na RAM interna. Suíte host
completa e `verify` passaram. O primeiro build (sem `Kconfig` no overlay)
perdeu a opção cache-safe e **não foi flashado**.
Ensaio autorizado: flash USB 1.12.2 em factory e uma OTA `--confirm` física
da mesma imagem para `ota_0`; SHA-256 `33e6a3b8295498911bc90c18847f1d50efc2f58cf0fcd95e43b31245156ca593`,
`running_valid=true`, checkpoint/IP e uptime estáveis. `ota_diag`: 19.749 ms,
2.629.248 bytes, 863 writes, zero falhas, 1.130 conclusões DMA, **zero
underruns bridge**, 106 flushes e 29 updates UI. Usuário e vídeo
`/home/moises/Vídeos/20261106_164400.mp4` confirmam sem piscada azul/ciano
durante upload; painel ficou azul somente no reboot. Sintoma não reproduzido
nessa execução, mas não prova que a causa histórica foi corrigida; DMA/flush
não confirmam eletricamente pixels no painel. Timeout restaurado em 1 minuto.
Repetição posterior, a pedido do usuário: mesma imagem instalada novamente
por OTA confirmada em `ota_0`, `running_valid=true`, checkpoint/IP e uptime
estáveis. Relato: novamente sem piscada durante upload, azul apenas no reboot.
Telemetria 18,034 s: bytes exatos, 837 writes/zero falhas, 1.032 frames DMA,
zero underruns, 83 flushes/22 updates UI. Não houve vídeo nessa repetição;
log em `/tmp/opencode/ota-diag-1.12.2-repeat-20261106.log` (0600). Dois ensaios
sem sintoma fortalecem a repetibilidade do resultado, mas não provam causa
raiz nem excluem falha rara; nenhuma nova OTA sem nova autorização.

## Planos de aplicativos e recursos

Os planos numerados em `docs/` organizam a evolução proposta; o plano 01 foi
finalizado no escopo aprovado de DNS/TCP/HTTPS explícitos. A ordem é
intencional: diagnóstico de rede, levantamento Wi-Fi, player, inspeção BLE, IA
e então recursos transversais.

| Plano | Escopo |
| --- | --- |
| `docs/01-network-diagnostics-plan.pt-BR.md` | Plano finalizado para DNS/TCP/HTTPS explícitos; registra decisões, limites de timeout/cancelamento, evidência e lacunas do roteiro manual integral. `docs/NETDIAG.md` detalha o contrato; `README.md` e `README.pt-BR.md` ensinam a usar os comandos. |
| `docs/02-wifi-survey-plan.pt-BR.md` | Levantamento passivo de APs e tendências de sinal. |
| `docs/03-audio-player-plan.pt-BR.md` | Player local no SD via codec/saída de áudio Tab5. |
| `docs/04-ble-inspector-plan.pt-BR.md` | Inventário BLE e inspeção GATT explícita, sem coleta de segredos. |
| `docs/05-lan-ai-assistant-plan.pt-BR.md` | Assistente de texto via servidor de IA confiável na LAN. |
| `docs/06-investigation-notebook-plan.pt-BR.md` | Sessões locais de notas e relatórios sanitizados. |
| `docs/07-environment-comparison-plan.pt-BR.md` | Comparação consentida de inventários e medições salvos. |
| `docs/08-guided-diagnostics-plan.pt-BR.md` | Fluxos determinísticos de diagnóstico por camadas. |
| `docs/09-voice-notes-plan.pt-BR.md` | Gravação e reprodução local de notas de voz. |
| `docs/10-mission-profiles-plan.pt-BR.md` | Perfis de escopo, limites e retenção por contexto de uso. |

Os planos consideram o runtime atual de aplicativos compilados, as portas e
grants do SDK, os serviços existentes de Wi-Fi/BLE/SD e os testes host. Eles
devem ser revisitados contra o código vigente antes de cada implementação.

## Plano de poweroff

- Testes reais em 13/out/2026: após correções de stack PSRAM e autoexclusão BLE,
  stop BLE ocorreu sem panic, seguido de BOD/USB disconnect. Usuário confirmou
  desligamento físico e pós-relight íntegro; `sys.info`/`ping` passaram e
  `cat /.poweroff-sync` retornou `1`. Usuário confirma cenários bateria-only,
  bateria+USB e cabo externo; canário/hash verificados nos dois primeiros.
  Fault/timeout têm cobertura host. Não há implementação pendente conhecida; ver
  `poweroff-implementation-plan.md` para o histórico de validação local e do CI remoto.
- Rodada com canário: cancelamentos `Y`/`yes` passaram; arquivo descartável de
  1272 bytes foi gravado e lido antes do shutdown (hash esperado
  `860367d95a4c84b3790ddf5306fc5d2807cfbce37e2c1e9128dfa4b18c96cc14`). Após
  uma confirmação `y`, usuário confirmou corte físico. Pós-relight `sys.info`/
  `ping` passaram e os 24 registros foram lidos exatamente; hash SHA-256 confere.
  Matriz de alimentação e falhas/timeout ainda pendente.
- Rechecagem posterior: agregado `make -C tests/host/keymap test` e os três alvos
  poweroff focados (`test_poweroff`, contrato e linker guard) passaram. Isso valida
  os cenários host/estruturais, não fault injection física no Tab5.
- Tentativa bateria + USB: boot/ponte/canário conferidos, uma confirmação admitida,
  USB desconectou às 20:30. Usuário confirmou corte físico; pós-relight `sys.info`/
  `ping` passaram e o canário permaneceu integral, com SHA-256 conferido. Cenário
  bateria+USB PASS.
- Cenário bateria-only executado pelo usuário e confirmado fisicamente; pós-relight
  `sys.info`/`ping` e readback/hash do mesmo canário passaram. Bateria-only e
  bateria+USB agora têm evidência de ciclo e persistência.
- Usuário confirmou ainda teste somente com cabo externo e que todas as formas de
  alimentação suportadas foram testadas. Não há hash pós-relight independente
  registrado para cabo-only; não falta outro ciclo de alimentação conhecido.

- Comando `poweroff` documentado em `README.md`/`README.pt-BR.md`; o catálogo
  legado chegou a 18 entradas `[terminal]` naquela entrega e hoje tem 12 depois
  da migração de `wifi`/`log`/`screen`/`battery`/`bluetooth`/`ssh` para
  aplicações de console. Comandos dinâmicos de apps registrados são linhas `[app]` extras;
  contratos de paridade/help/BLE são atualizados com a nova entrada, não relaxados.
- Validação local: agregado PASS, gcovr 86.9% linhas / 95.5% funções / 59.3%
  branches (gates 80/94/59); guard 61 TUs cobertas e 16 hardware allowlisted,
  build ESP-IDF/linker PASS. Quality Gate remoto PASS no commit b0ce47f.
  Stack PSRAM foi admitida, BLE avançou sem assert, e o usuário confirmou
  desligamento físico e pós-relight correto. A barreira `.poweroff-sync` persistiu.
  O Quality Gate remoto do commit `b0ce47f` (run `38476339304`) é evidência
  histórica; este snapshot também tem evidências locais registradas no plano.

- `tools/poweroff_link_guard.py` verifica no cross-reference map GNU que
  `ff.c.obj` realmente chama os hooks `__wrap_ff_disk_write/ioctl` do poweroff,
  não apenas que existem no ELF. CMake intercede os símbolos públicos `ff_disk_*`;
  erros, inclusive FSInfo que FatFS R0.15 mascara, são sticky e impedem unmount/
  pulso. CI roda o guard após build; `test_poweroff_link_guard.py` valida fixtures
  positivas e ausência/owner incorreto/hooks não referenciados. Não acessa drive.

- `components/cyberdeck/include/apps/ssh/cyberdeck_known_hosts_file.h` e
  `components/cyberdeck/src/apps/ssh/cyberdeck_known_hosts_file.cpp` controlam READ/WRITE, leitura
  bounded de known_hosts (128 KiB/linha 4096), write parcial/EINTR, fsync e
  fechamento verificado. `ssh_client` usa export/parse/comparação de chaves da
  libssh (incluindo matching de host/porta/hash), mas não seu I/O com fclose
  ignorado. `test_known_hosts_file.cpp` cobre o helper real com wrappers de
  falhas e gate; symlinks/arquivo oversized/erro de fechamento falham fechado.

- `components/cyberdeck/include/platform/power/cyberdeck_poweroff.h` e
  `components/cyberdeck/src/platform/power/cyberdeck_poweroff.cpp` implementam controller one-shot,
  ordem de quiescência com deadline global de 45 s, watchdog que mantém recursos
  vivos em timeout, barreira de metadata SD e pulso de fábrica B/P4. A task não
  faz teardown sob lock LVGL; UI apenas agenda e fica bloqueada/pausada. A admissão
  retorna causa tipada para coordinator ausente, one-shot consumido, fence ou
  alocação de watchdog/task; task principal mantém stack de 8192 bytes explicitamente
  alocada na PSRAM (`xTaskCreateWithCaps`/`MALLOC_CAP_SPIRAM`), habilitada por
  `CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM` em `sdkconfig.defaults`, preservando stack
  mesmo com heap interno fragmentado; falha na criação registra heap livre e
  maior bloco MALLOC_CAP_8BIT e INTERNAL|8BIT uma única vez via seam
  host-testável. Snapshots instantâneos auxiliam diagnóstico, mas não provam
  causa única. A
  shell distingue admissão da conclusão assíncrona.
- `cyberdeck_shell_session` exige linhas exatas `poweroff` e `y`, cancela qualquer
  outra confirmação ou Escape e impede retry. Cat tem quiesce permanente bounded;
  auditoria mantém recursos em timeout e recusa corte com export pendente.
- A instância única de SD em `app_main` também é publicada por `bind_global`:
  Wi-Fi config, backend de audit, Serial fs.write e known_hosts SSH usam leases;
  logger usa fence/leases próprios e é drenado após seus clientes. Falhas de
  fechamento/persistência são sticky e bloqueiam sync/unmount/corte.
- `screen_off_quiesce` drena FIFO de NVS por sentinel/ACK; BLE para antes de
  Wi-Fi; HTTP e Serial reportam falhas sem liberar recursos vivos. O BSP faz
  unmount VFS antes de retirar o LDO SD. `.poweroff-sync` é barreira FatFS de
  metadata, não sync global nem substituto do fsync/close por proprietário.
- `test_poweroff.cpp` liga o controller, metadata barrier e pulso reais com
  ports/wrappers de falha; `test_poweroff_contract.py` confirma wiring dos fences
  e BSP. `test_cat_worker_runtime.cpp` liga o worker ESP real com adapters em
  `cat_runtime_shim/`, shims compartilhados do logger e barreira em read: timeout
  preserva fila/lease, reject de start/enqueue, completion/join antes de cleanup
  único, no-reopen. Novos alvos entram no agregado/coverage. Teste no Tab5
  confirmou admissão com stack PSRAM, stop BLE sem panic e ciclo físico básico
  confirmado pelo usuário; pós-relight, `sys.info`/`ping` e marcador `.poweroff-sync`
  passaram. A matriz HW integral segue pendente no plano.

- `poweroff-implementation-plan.md` registra aprovações, implementação global,
  estratégia de sync/FatFS/BSP, matriz REQ/evidência/estado e gates restantes.
  É controle de progresso, não prova de corte físico.
  `tests/host/keymap/poweroff_traceability.md` mapeia os contratos host para
  REQ-POWER/AC-POWER e evidencia observador de falha de criação da task.
  `tests/manual/poweroff-validation.pt-BR.md` orienta flash pelo usuário,
  confirmação/cancelamento, rail/alimentação e persistência após religar.
  As notas históricas Stage 1 abaixo não delimitam o poweroff global atual.

## Atualizacao de recuperacao de eventos

- `test_event_log_runtime.cpp` acrescenta `partial-init`: falha injetada de
  criação do worker binário após iniciar `event_text`, restauração do hook
  serial, rejeição de novas operações, preservação dos handles de fila e
  quiescência/idempotência sem reopen. O shim oferece falha one-shot por nome
  e associa handle ao evento de startup para completion/join bounded.
  Esta cobertura não substitui o fence global de SD nem testes físicos.
- Validação local em 13/out/2026: agregado com coverage e gates gcovr
  80/94/59 passam (86.9% linhas, 95.3% funções, 61.0% branches); guard confirma
  59 TUs cobertas e 16 hardware allowlisted. Build ESP-IDF passa. O plano
  registra a evidência local, o resultado remoto histórico e a validação de corte físico.
- `text_log_task` aguarda completion do proprietário binário antes de parar e
  reconsulta a fila após observar completion, evitando perder publicação que
  correu com o timeout de receive. `quiesce-race` força um receive textual
  expirado enquanto o binário está retido em fsync e exige projeção única após
  a liberação. `partial-init` e `quiesce-race` entram nos cenários padrão do
  Makefile; permanecem lacunas de drain multi-item e outros pontos de init.

- Milestone 2 adiciona stop cooperativo dos workers proprietários após fence:
  `event_log_quiesce` aguarda leases e completion lógico, cada worker drena sua
  fila e fecha o próprio arquivo, e falhas binárias permanecem sticky até reboot.
  Timeout mantém `CLOSING`; uma nova chamada usa orçamento próprio. `CLOSED` é
  publicado somente após drain/completion sem falha. Projeção textual segue
  best-effort; recursos estáticos são preservados. Esta implementação requer
  revisão e os cenários M2 do tester antes de ser considerada validada.
  Revisão deste batch: a falha de init após iniciar apenas o worker textual
  mantém `CLOSING` e seus recursos; quiesce sinaliza stop e espera seu drain.
  Chamadores concorrentes reavaliam as condições atômicas de lease/completion
  após todo wake (o semáforo é apenas uma notificação), com deadline monotônico
  local; nenhum defeito adicional foi confirmado nesta inspeção.
- Histórico do milestone intermediário de lifecycle:
  `event_log_init` usa estados atômicos e publica `OPEN` somente após criar
  filas, semáforos, hook e workers; as APIs de I/O usam admission leases
  contadas até o fim da operação, incluindo o fechamento dos snapshots textuais.
  `event_log_quiesce(timeout_ms)` fecha o fence e aguarda leases, mas retorna
  explicitamente `ESP_ERR_TIMEOUT` mesmo após drenagem: este milestone não para
  workers, fecha arquivos/filas nem publica `CLOSED`, e não deve ser aceito ou
  liberado como quiescência concluída. Falha de init depois de criar qualquer
  worker mantém `CLOSING` e todos os handles/recursos estáticos preservados até
  reboot; init subsequente falha fechado. Falha anterior a workers faz rollback
  e pode retornar a `UNINITIALIZED`. `event_log_latest` permanece leitura da
  memória recente sob mutex e não participa do fence SD. Stop/completion e
  cleanup controlado pertencem ao milestone 2.

- `components/cyberdeck/src/platform/logging/event_log.cpp` mantem
  `events.log` como fonte binaria e projeta best-effort em `events.txt`, com
  rotacao `.1`..`.7` limitada a 1 MiB por arquivo; estado recente e coordenacao
  da projecao usam locks separados, e a leitura textual abre um snapshot
  bounded de descritores antes de liberar a coordenacao para I/O SD. O task de
  projecao tem rollback explicito no init; `event_log_text_size` e
  `event_log_text_read` fornecem leitura somente leitura bounded a 1024 bytes,
  com linhas normalizadas e timeout de mutex preservado.
  O task de log e acordado explicitamente após enfileirar eventos normais ou
  duráveis, mantendo uma espera de fallback bounded; a fila durável continua
   sendo sondada antes da espera e o ACK só ocorre após persistência/fsync; a
   API `event_log_write_durable` usa fila durável bounded prioritária, retorna
   `ESP_ERR_NO_MEM` somente quando nenhum enqueue foi aceito (retry seguro) e
   `ESP_ERR_TIMEOUT` quando o ACK de uma requisição já aceita expirou (sem
   retry, evitando duplicação por token de time_sync). A fila normal é drenada
   com `xQueueReceive(s_queue, &record, ...)` somente após a fila durável e
   antes do fallback de notify; binary e projection continuam separados.
- `components/cyberdeck/src/apps/serial/cyberdeck_serial_bridge.cpp` adiciona
  `events.read`, stream NDJSON em chunks Base64 de no maximo 1024 bytes.
- O serializer de `ui.dump` é compartilhado por produção e host em
  `include/apps/serial/cyberdeck_ui_dump_serializer.h`: clamp UTF-8 até 120 bytes,
  octetos UTF-8 inválidos são escapados individualmente como `\\u00XX` para manter
  JSON válido, JSON dos nós, limite 64 nós/3500 bytes e `truncated` de topo. `dump_obj` usa
  essas funções; `test_serial_ui_dump.cpp` executa o seam real em limites de
  texto, UTF-8, presença/ausência dos flags e bounds. O contrato Python apenas
  confirma o wiring produção→seam.
- `components/cyberdeck/src/apps/screenshot/screenshot_server.cpp` expoe o
  endpoint local fixo `GET /events.txt`, sem aceitar caminho arbitrario, junto
  do servidor HTTP existente.
- `tests/host/keymap/test_event_projection_contract.py` cobre
  TEST-EVENT-BOOT/APPEND/ROTATE/READ/SECURITY/REGRESSION: inicializacao e
  append best-effort, mutex/I-O desacoplado, timeout tipado, rollback de
  init/task, snapshot paginado estável sob rotação, normalização CR/LF,
  rotacao bounded, leitura somente leitura/EOF, stream Serial-JTAG
   `events.read`, separacao entre append duravel e I/O da projection, consumo estrutural da fila normal antes do fallback de notify,
   ACK/timeout durável sem duplicação por token, endpoint HTTP fixo e preservacao dos contratos Serial-JTAG
  existentes. `event_projection_traceability.md` mantém a matriz REQ/AC ->
  TEST; o alvo isolado `make test_event_projection_contract` também entra no
  agregado host `make test`. Como a implementação depende de ESP-IDF/SD, os
   cenários de I/O são contratos estruturais e modelos bounded determinísticos.
 - `tests/host/keymap/test_event_log_runtime.cpp` liga o TU real do event log
   com shims host dedicados (`event_log_shim/`) para filas, semáforos, tasks,
    BSP, timer e ESP logging, diretório SD temporário e `--wrap=fsync`. O runtime
     caracteriza init, append normal, ACK durable após fsync e falhas de
    write/fsync, além de timeout/lifetime determinístico do caller e backpressure
     da fila durável no TU real. Os cenários isolados `preinit`/`quiesce-fence`
     comprovam INVALID_STATE pré-init, timeout sticky e rejeição de writers/
     readers posteriores; `TEST-EVENT-VPRINTF-FENCE` observa forwarding serial
     sem persistência e `TEST-EVENT-QUIESCE-FENCE` bloqueia `fread(events.txt)`
     para provar lease ativa, timeout e retry sticky. Os cenários
     `mount-when-open`/`fenced-mount` controlam a presença do handle SD no shim:
     com o coordenador aberto e sem handle o logger tenta `bsp_sdcard_mount`
     (controle negativo) e, com o coordenador drenado/CLOSED, não tenta montar
     e mantém os registros no anel de memória. `ensure_sd_mounted` consulta
     `cyberdeck_sd_io::global_fenced()` antes de qualquer acesso ao BSP SD.
     Os cenários `text-read-open`/`text-read-fenced`/`text-read-inflight-quiesce`
     cobrem F1: com o logger OPEN e SD não fenced, `event_log_text_size/read`
     servem bytes; com o fence ativo (volume montado) `text_size` devolve 0 e
     `text_read` devolve `ESP_ERR_INVALID_STATE` sem stat/fopen; e uma leitura em
     voo mantém o lease de operação, fazendo `event_log_quiesce(20)` retornar
     `ESP_ERR_TIMEOUT` até ela liberar e `quiesce` publicar CLOSED.
     O milestone não prova shutdown nem quiescência final. A matriz
       `tests/host/keymap/event_log_shim/event_log_shim.{h,cpp}` extrai os adapters
        host e oferece introspecção passiva de snapshots imutáveis da fila (handle,
        capacidade, tamanho de item e depth sob mutex), enumeração dos handles válidos
        registrados por `xQueueCreateStatic` sem lock aninhado, e espera bounded por depth;
       `test_event_log_shim.cpp` valida fila bounded FIFO/cópia e backpressure
       comportamental em fila de 4 ponteiros (rejeição cheia, sender bloqueado,
       wake no receive, payload/order preservados), semáforos e
      espera por deadline/wake com ticks falsos. A barreira de registro do timed wait
      e os wakes do fake clock sincronizam notificacoes sob o mutex de cada wait,
      evitando lost wakes sem confundir avanço de ticks com wake antecipado. O shim oferece barreiras de
      registro imediatamente antes de waits por notificação e timed waits; os testes separam
     wake unitário, contagem acumulada gated (`clear=false`/`clear=true`) e
      timeout fake-clock após registro do timed wait, aguardando conclusão das tasks. Não há
       `test_event_log_runtime.cpp` também caracteriza timeout/lifetime no TU real:
       após reter o fsync binário, avança o fake clock por 250 ms e exige
       `ESP_ERR_TIMEOUT` do caller; após liberar o fsync, o token aceito persiste
       exatamente uma vez. Em backpressure, mantém o worker retido no fsync:
       um request in-flight e quatro requests em fila são aceitos e expiram como
       `ESP_ERR_TIMEOUT`; após a liberação, cada um dos cinco tokens aceitos
       persiste exatamente uma vez. O sexto pedido retorna `ESP_ERR_NO_MEM` e
       seu token não aparece no log. Esses cenários caracterizam o logger atual,
       não implementam nem provam quiesce/fence. `make test_event_log_shim`
      é alvo isolado. O shim mantém handles/task threads joinable: `wait_for_test_task`
      observa completion com timeout, `join_test_task` só aceita task concluída,
      e cleanup libera handles já joined. `vTaskDelete(NULL)` só marca self-delete
      solicitado para retorno natural do callback; casos TEST-SHIM-TASK-COMPLETION-JOIN
      e TEST-SHIM-TASK-TIMEOUT provam completion/join e timeout sem falso completion.
      O runtime event-log não termina workers nesta etapa e preserva `_exit` para
      seus loops infinitos; nenhum join é feito em worker vivo.
        `test_event_log_runtime.cpp` inclui os casos M2 `quiesce-fence` (reader
        lease bloqueada, timeout/retry, close do owner, idempotência e no-reopen)
         e `sticky-close`, `sticky-write`, `sticky-fsync` e `worker-timeout-retry`.
         Os wrappers witness falhas binárias write/fsync após a API void e quiesce
         sticky; o worker real retido no fsync comprova timeout e retry com
         orçamento novo, persistindo o registro uma vez. O wrapper de
        fclose só injeta falha no descritor canônico `events.log`. A matriz
          `event_log_traceability.md` registra os cenários M2 já comprovados,
           incluindo falhas separadas de fwrite/fsync/fclose da projection durante
           quiesce, preservação do sucesso binário e corrida de caller durable timeout
              versus quiesce; `TEST-QUIESCE-M2-WORKER-COMPLETION` enfileira evento
                identificável, bloqueia fwrite em `events.txt`, inicia quiesce
                concorrentemente e prova que não teve sucesso antes da liberação e
                 drain. Identifica `s_quiesce_changed` pela ordem de criação,
                correlaciona nomes de startup a `std::thread::id` diretos, exige
                fechamento por worker antes do give e nenhuma operação de arquivo/
                fila depois. Prova drain de uma projection aceita, não de fila
                 múltipla; init parcial permanece gap explícito. `quiesce-race`
                 retém o worker binário em fsync, registra dois callers com budgets
                 independentes, avança além do deadline curto e exige timeout
                 somente de A antes de liberar o worker; B conclui após persistência/
                 drain e o close ocorre uma vez. O alvo runtime aceita `SCENARIOS=`
                 para executar somente cenários selecionados.
         `tests/host/keymap/event_log_traceability.md` separa essa evidência runtime
     dos contratos estruturais existentes; `make test_event_log_runtime` compila
      e executa o TU real no agregado host e no alvo isolado, usando root
      temporário por execução e mantendo os perfis gcov no diretório de teste
      para o gcovr/scope guard da mesma CI. `make clean` remove binários e
      sidecars gcov; o TU deixa a allowlist do coverage scope guard.
      Somente esse alvo define `CYBERDECK_EVENT_LOG_TEST`; o observer de release
      é implementado no TU de teste e sua execução após ACK durable é aguardada
       com watchdog bounded. O wrapper fsync identifica por caminho canonicalizado
       o descritor exato `<EVENT_LOG_TEST_ROOT>/logs/events.log`: somente esse
       descritor pode consumir a barreira binária ou a falha injetada; fsync de
       `events.txt` delega imediatamente ao host. O runtime comprova projeção
       fsync enquanto o fsync binário está retido. Todos os waits de sincronização do harness runtime
       e shim expiram em cinco segundos e falham explicitamente.

Mapa de navegacao do ambiente operacional embarcado do M5Stack Tab5
(ESP32-P4), integrado sobre FreeRTOS/ESP-IDF. Os caminhos abaixo sao relativos
a raiz do repositorio.

## Visao geral

### Editor de texto (`edit`)

- `components/cyberdeck/include/apps/editor/cyberdeck_editor_model.h` e
  `src/apps/editor/cyberdeck_editor_model.cpp` formam o modelo host-testavel:
  buffer de 12000 bytes, historico undo/redo heap-backed bounded por 8 snapshots
  e 32768 bytes por trilha, edicao UTF-8 em fronteiras bounded de codepoint,
  busca, teclas direcionais,
  gesto e conversao UTF-8/UTF-16 LE/BE/Windows-1252. Arquivos novos sao UTF-8
  sem BOM/LF; arquivos existentes preservam codec, BOM e EOL.
- `include/apps/editor/cyberdeck_editor_app.h` e `src/apps/editor/cyberdeck_editor_app.cpp`
  registram `cyberdeck.editor` como foreground compilado e implementam `edit`,
  parsing bounded de argumentos para `edit <arquivo>`, confirmacao de save-as sem mutacao antecipada,
  entrada validada pelo window manager e save atomico via SDK. O catalogo declara
  `edit` uma unica vez no campo de comandos.
 - `cyberdeck_app_storage.{h,cpp}` expoe leitura bounded e a transacao de escrita
  temporario -> flush/fsync_file -> commit sem overwrite no mesmo diretorio; se o
  destino existir, o backend serializa a reserva do sidecar exclusivo `.rollback`,
  move o original para backup e tenta restaurar em falha. O resultado distingue
  stage/errno primarios de rollback_stage/rollback_errno e rollback_attempted;
   `fsync_directory` e best-effort. A facade resolve caminhos relativos com
   cwd virtual `/data`, aceitando alvos absolutos apenas quando a resolucao
   permanece no namespace mutavel; recusas de politica nao reutilizam errno
   stale. Cada chamada revalida grant e
  lifecycle; o backend permanece confinado e nao entrega
  VFS/descritor ao app. A leitura do editor usa o `cat_bounded`, que preserva
  ENOENT somente para ausencia real, com rejeicao por tamanho antes da abertura
  e nunca trunca a resposta; EACCES/ELOOP/EMFILE e falha de secure-open
  permanecem erros. O grant de input e revalidado no execute/handle_key apos o
  ciclo running. fsync usa somente descritor de escrita. O app e registrado
   em `cyberdeck_system_apps.cpp`.
- `include/platform/display/cyberdeck_editor_view.h` e
  `src/platform/display/cyberdeck_editor_view.cpp` formam a superfície LVGL
  própria do editor: slots fixos para linhas, documento/cursor e uma única linha
   bounded de rodapé para os atalhos `Ctrl+F Buscar`, `Ctrl+S Salvar` e
   `Ctrl+Q Fechar`, além da sigla do encoding, com capacidade calculada pela
    altura útil atual.
   Falhas de Ctrl+S e Ctrl+Q+Enter mantêm `save_diagnostic` no status/footer
   bounded visível do editor, além do event log/scrollback; atalhos diferentes
   de Ctrl+S limpam o diagnóstico anterior antes de executar, enquanto Ctrl+S
   limpa no início de `save_current` e preserva/repopula o diagnóstico em falha;
   fechar sem salvar também limpa o estado. `render_terminal` alimenta
   o footer sem ocultar a mensagem pelo estado de atalhos/diálogo/encoding.
  `set_bottom_inset` reduz a superfície quando o teclado virtual ocupa a base;
  eventos de resize recalculam footer, slots e limites de scroll/cursor para
  retrato/paisagem. O render permanece bounded e corta somente em fronteiras de
  codepoint UTF-8, com toque/gesto preservado. A UI a cria após o contexto do
  window manager e a destrói no teardown; a view não acessa VFS nem serviços.
- A superfície e o roteamento cobrem `TEST-EDIT-UI/INPUT/COMMANDS/DIRTY/NEW`,
  `TEST-EDIT-SAVE-FAILURE/LIFECYCLE/SERIAL`: atalhos e confirmação permanecem
  na app, enquanto a view só renderiza e traduz scroll bounded. Ctrl+C/V/X são
  rejeitados explicitamente (clipboard ainda não faz parte da UX), e o teclado
  virtual roteia caracteres, Enter, backspace e setas para o mesmo modelo do
  teclado físico.
- `tests/host/keymap/test_editor_model.cpp` cobre limites, UTF-8, UTF-16 LE/BE,
  Windows-1252, rejeicao de binarios/bytes invalidos, EOL e undo/redo;
   `test_editor_runtime_contract.py` verifica SDK/VFS, facade de storage unica,
   dispatch de `edit`, ENOENT de arquivo ausente, documentacao, limite e save
   atomico/fsync, trim/save-as, wiring de input, rejeicao oversized antes de
      abrir e CR isolado. `test_editor_save_contract.py` executa um fake backend
      host comportamental (lambdas de falha) e fixa resultados estruturados de
       storage (status, stage, errno e campos de rollback), ordem write-temp -> flush/fsync -> rename,
      fsync de diretorio best-effort, preservacao do original/dirty/dialog em
      falhas, orphan `.tmp`, revalidacao de grant/lifecycle, Ctrl+S,
      Ctrl+Q+Enter, D, ENOENT versus EACCES/ELOOP/EMFILE e orphan temporario.
      `test_storage_facade.cpp` liga os TUs reais de storage facade e shell
      local; um seam de linker redireciona `/sdcard` para um diretório
      temporário confinado e cobre a transação real write-temp -> flush/fsync
       -> rename -> fsync-directory, destino existente/ausente, colisão `.rollback`
        sem overwrite, preservação do original e sidecars, leitura, falhas de I/O e grant revogado.
       O wrapper `link` falha somente publicação e restauração identificadas pelos paths completos;
       o cenário confirma errno/stages estruturados e destino ausente com backup/temp íntegros.
      `test_editor_surface_contract.py` cobre a superfície
      e2e, slots bounded, footer de uma linha bounded com atalhos e UTF-8/UTF-16LE/
      UTF-16BE/Windows-1252, truncamento com sigla preservada, altura dinâmica,
      inset de teclado virtual, retrato/paisagem/resize, cursor/scroll clampados, cursor UTF-8,
     scroll/gesto, atalhos/diálogo, arquivo novo, falhas atômicas,
      grants/teardown e integração no Makefile. `test_ui_resource_contract.py` contabiliza a superficie
   do editor e seu teardown. O harness de capabilities inclui explicitamente a
    storage facade para manter o agregado host compilavel. Os contratos de runtime, save e superfície são executados por `make test`; o app
  estruturalmente coberto permanece na allowlist explicita do scope guard.
  A matriz formal `tests/host/keymap/editor_traceability.md`
    rastreia `REQ-EDIT-01..19`/`AC-EDIT-01..19` para
  `TEST-EDIT-RUNTIME`, `TEST-EDIT-VFS`, `TEST-EDIT-CODEC`, `TEST-EDIT-MODEL`,
  `TEST-EDIT-SAVE`, `TEST-EDIT-INPUT` e `TEST-EDIT-DOC`, incluindo cenarios
  positivos, negativos, de limite e de falha.

- Plataforma: ESP-IDF 6.1, LVGL >=9.6,<10.0, BSP `m5stack_tab5` 1.3.2.
- `version.txt` na raiz define `PROJECT_VER` pelo mecanismo nativo do ESP-IDF
  (prioridade sobre argumentos VERSION e `git describe`) no formato
  `MAJOR.MINOR.PATCH` sem padding; inicia em `1.0.0`. `esp_app_desc_t::version`
  alimenta o título da UI `CYBERDECK5 <version>`, que aceita segmentos decimais
  sem zero-padding dentro dos limites dos buffers e aplica clipping no slot de
  30%. A política de bump está em
  `AGENTS.md`; versões de manifests de apps são independentes.
  Candidata `1.7.0` autorizada pelo operador em 05/11/2026: `1.6.0` surgiu em
  `0917276`, mas o ultimo codigo funcional validado é `39953bf` (mesmo hash
  de binário que os commits documentais seguintes). Não etiquetar `0917276`
  como se fosse essa imagem nem etiquetar um commit que não introduziu a
  versão. `912e291` introduz `1.7.0`: build/readback factory SHA-256
  `d4404708764ce6d8d49050ded73c35a86a93ad346e7dd96cbbc6f7cbeeca241a`,
  flash/boot `sys.info`/header/pwd/HTTP bateria aprovados no Tab5; ver
  `docs/OS-PHASE5-RELEASE-GATE.pt-BR.md`. Sem tag `v1.7.0` até aceite explícito.
- Aplicacao: uma unica tela TUI LVGL, com header, relogio, indicador Wi-Fi, bateria e terminal.
- Organizacao: `components/cyberdeck/src/apps/` contem fluxos de produto;
  `components/cyberdeck/src/platform/` contem integracoes de hardware e runtime.
- A logica pura e extraida para testes host; `main/app_main.cpp` faz a composicao
  das implementacoes dependentes do ESP-IDF.
- A inicializacao da bateria e um fluxo nao fatal: o reader INA226 publica
  snapshots a partir de task dedicada e a UI apenas os consome.
- Artefatos de cobertura gcov comprimidos (`*.gcov.json.gz`) sao ignorados pelo
  Git para manter o repositorio livre de relatorios gerados.
- A arquitetura atual fica em `docs/ARCHITECTURE*.md`; o registro historico de
  decisoes, fases e evidencias fica em `docs/OS-TRANSFORMATION-PLAN.pt-BR.md`.
  O plano executavel vigente e `docs/OS-IMPLEMENTATION-PLAN.pt-BR.md`. O produto
  integrado combina
  FreeRTOS/ESP-IDF/BSP com as camadas cyberdeck5 `platform/hardware`,
  `system runtime`, SDK e apps; o cyberdeck5 nao implementa kernel proprio.
- `docs/OS-MATURITY-ASSESSMENT.pt-BR.md` analisa essas responsabilidades pela
  lente de Tanenbaum, considerando o produto integrado e o alvo dedicado Tab5.
  Registra as 12 apps de `cyberdeck_system_apps.cpp`, a diferença entre apps
  registradas e ativas, os limites de grants/quotas e o boot atual IDF 6 com
  preparo ESP-Hosted antes do mount SD obrigatório. Nao atribui percentuais
  sem metodo nem trata loader, syscalls, POSIX ou isolamento como requisitos.
- `docs/OS-IMPLEMENTATION-PLAN.pt-BR.md` define premissas, criterios OS-TAB5,
  inventario de apps/funcionalidades e criterios OS-TAB5-01..08. As fases cobrem
  baseline de compatibilidade, contratos de recursos, medicao antes/depois de
  otimizacoes, confiabilidade fisica, modelo de ameaca e release; nao propoem
  kernel proprio ou boot degradado SD nao implementado. Gatilhos de mudanca de
  escopo exigem reavaliacao arquitetural. A Fase 5 referencia
  `docs/OS-PHASE5-RELEASE-GATE.pt-BR.md`: identidade histórica da imagem `1.6.0`
  e preparação da candidata `1.7.0`, gates
  host/verify/build, validacao fisica por mudanca funcional, limites conhecidos
  e politica de tag de release; nao confundir commit documental com firmware.
  Registra o Quality Gate remoto verde de `fb6214c` (run `42114544943`) e a
  decisao de integrar em `develop` sem criar tag de release.
- `docs/OS-RESOURCE-CONTRACTS.pt-BR.md` audita a Fase 2: fronteiras das apps,
  adapters e SDK, filas/buffers/tasks criticos, dono, limite na fonte,
  overflow/teardown, ordem de locks e exclusoes do gate SD. O contrato host
  `tests/host/keymap/test_os_resource_contract.py` confronta boot, grants,
  leases, filas e quarentena com o codigo de producao e roda no agregado do
  Makefile. Nao prova limites de stack ou quiescencia fisica no Tab5; Fase 3.
- `docs/OS-PHASE3-BASELINE.pt-BR.md` inicia a Fase 3: matriz de cenarios seguros
  versus falhas condicionadas, primeira observacao fisica sem flash (fw 1.5.0,
  sem hash atestado) e lacunas de heap minimo/stack/boot/apps. A serie HTTP
  read-only de bateria em `tests/manual/evidence/phase3-battery-20261105.csv`
  foi coletada pelo `tools/collect_battery_series.py` (1 Hz, 60 amostras);
  `test_phase3_battery_collector.py` valida a ferramenta sem rede no agregado
  host, inclusive rejeicao de URL nao HTTP/sem host antes de abrir conexao ou
  criar CSV (Bandit B310). O `tools/collect_sysinfo_series.py` usa uma unica
  sessao Serial-JTAG para 60 amostras a 1 Hz de heap/uptime; a serie em repouso esta em
  `tests/manual/evidence/phase3-sysinfo-20261105.csv`, com contrato host
  `test_phase3_sysinfo_collector.py`. Evidencia de estado estavel nao aceita
  transientes nem fase completa. A matriz host de falhas exercita
  `test_time_sync`, `test_netdiag_controller`, `test_wifi_event_dispatch` e
  `test_net_coordinator` sem tocar no hardware; nao substitui reconexao fisica.
  A tabela de alcance da telemetria identifica
  `handle_sys_info` (heap instantaneo), logs `HOSTED_DIAG` no `main/app_main.cpp`
  (boot parcial), high-water do scan de musica e diagnosticos/trace do player,
  distinguindo-os de minimos historicos e budgets ainda nao medidos. Validacoes fisicas historicas confirmadas
  pelo usuario sao registradas separadamente; nao equivalem a aceite no fw
  1.5.0 observado antes desta instrumentacao.
  A entrega 1.6.0 adiciona em `sys.info` minimos por regiao ESP-IDF para heap
  interno/DMA/PSRAM e high-water da propria task serial em bytes (campos
  opcionais ao ler imagens antigas). `tools/collect_sysinfo_series.py` inclui
  esses campos na serie; `main/app_main.cpp` registra `app_main_complete` com
  `t_us` e `boot_ready` para medir o trecho final do boot em um log completo.
  Testes: `test_serial_sysinfo_wifi.cpp` e `test_phase3_sysinfo_collector.py`.
  Flash validado do snapshot `0917276` em `/dev/ttyACM0` com binario SHA-256
  `4dbe949e3f0fa5a971d6c9c36c2acab0f1a9cd0910aed36c3bcc803b017f5f4e`:
  boot/checkpoint normal, 60 amostras seriais e 60 HTTP sem falhas,
  tres screenshots e arquivo SD descartavel criado/lido/removido. Evidencias
  redigidas em `docs/OS-PHASE3-BASELINE.pt-BR.md`; CSVs versionados em
  `tests/manual/evidence/phase3-{sysinfo,battery}-1.6.0-20261105.csv`.
  O screenshot reserva uma vez `s_snapshot_storage` em
  `components/cyberdeck/src/platform/display/cyberdeck_display_port.cpp`;
  a copia temporaria do frame e liberada, nao confundir cache com leak.
  Incidente de ensaio sem playback: `ui.type "music status"` com player em
  foreground envia Enter e aciona `cyberdeck_music_manager::action::toggle`;
  o ACK da ponte nao e retorno do shell. A consulta segura e o novo comando
  NDJSON `music.status`, em `cyberdeck_serial_bridge.{h,cpp}` e
  `tools/cyberdeck_cli.py`: usa `global_application().player_snapshot()` e
  `queue_scan_active()` atomico, responde estado/progresso/contagem sem
  titulo/caminho nem tecla injetada; `test_serial_sysinfo_wifi.cpp` cobre
  parser, ausencia de app, payload bounded e privacidade. O roteiro de
  `tests/manual/music-player-validation.pt-BR.md` foi corrigido.
  `tools/collect_music_status_series.py` coleta `music.status` + `sys.info`
  na mesma sessao Serial-JTAG a 1 Hz, sem copiar metadados privados; seu
  contrato isolado e `test_phase3_music_status_collector.py`.
  Imagem `96cc6bd` flashada com SHA-256
  `ca6aaa61595a25de9f1b80441fb04e8680f95afdf0c8ed4884f0eece4afffcd9`:
  `music.status` antes do app -> player_not_running; depois da abertura ->
  stopped/14 faixas/scan encerrado; serie 60/60 a 1 Hz sem playback, CSV
  `tests/manual/evidence/phase3-music-status-1.6.0-20261105.csv`.
  Nao mediu duracao do scan nem stack do worker; detalhes e hash do CSV em
  `docs/OS-PHASE3-BASELINE.pt-BR.md`.
  `ui.escape` na ponte Serial-JTAG injeta somente `LV_KEY_ESC` pela mesma fila
  bounded de `cyberdeck_keyboard_input`; o gate screen_off impede interacao
  com app oculta, e o ACK nao prova efeito. A CLI expoe `ui.escape`; validar
  fechamento pelo `term.dump`/`ui.dump`. Testes host em
  `test_serial_screen_guard.cpp`, `test_serial_screen_guard_contract.py` e
  `test_term_dump_cli.py`.
  Snapshot `84c67d2` flashado (SHA-256
  `ef4bacfb1ecb8e52d722d17de1711f1523a245a58274dda96128af983fbdc53c`):
  `ui.escape` fechou player e editor limpo, confirmado por `music.status`,
  `ui.dump`, `term.dump`, `cat` do arquivo inexistente e uptime monotônico.
  Ver `docs/OS-PHASE3-BASELINE.pt-BR.md`; recusa com tela apagada e wake foram
  confirmados no dispositivo.
  Proxima instrumentacao: `scan_measurements` em
  `include/apps/music/cyberdeck_music_model.h` representa duracao em ms e
  minimo livre da stack (bytes) por scan queue/browser; `cyberdeck_music_app.cpp`
  registra no worker antes de sinalizar conclusao, com leitura sincronizada
  via `application::scan_metrics()` em `cyberdeck_music_app.h`. A ponte expoe
  `music.scan` read-only em `cyberdeck_serial_bridge.{h,cpp}` e a CLI em
  `tools/cyberdeck_cli.py`. `collect_music_status_series.py` agora inclui as
  duas medicoes por amostra, sem metadados de faixas. Testes:
  `test_music_app.cpp`, `test_serial_sysinfo_wifi.cpp`,
  `test_phase3_music_status_collector.py`, `test_term_dump_cli.py` e
  `test_music_scan_stack_contract.py` (high-water capturado/publicado antes do
  sinal de conclusao, depois logado com o mesmo valor antes da delecao).
  Snapshot `39953bf` flashado (binario SHA-256
  `5e355d17772c5fe62c47b637a6a672cc64ef4e177947adf024db3b25764f59c2`):
  fila 472/354/353 ms, folga 2688/2704/2704 B, browser 10 ms/3824 B na
  primeira abertura; `browser.completed=false` nas reaberturas porque o modelo
  estava em cache. CSV de 60 amostras a 1 Hz em
  `tests/manual/evidence/phase3-music-scan-1.6.0-20261105.csv`; detalhes e
  limites da evidencia em `docs/OS-PHASE3-BASELINE.pt-BR.md`.
  Readback fisico `read-flash 0x10000 0x27a6e0` com esptool no unico slot
  factory e SHA-256 igual a `build/cyberdeck5.bin`; sem dump no repo. Editor
  descartavel edit/save/cat/rm confirmou round-trip simples em `/data`, sem
  transferir aceite para falha real de FAT/SD. Evidencias e limites no baseline.
  `tests/manual/serial-bridge-validation.pt-BR.md` documenta readback bounded
  do slot factory, comparacao de hash e reboot normal, sem publicar dump bruto.
  GET /battery a 1 Hz no mesmo binario registrou corte natural 8198→8201 mV,
  CHG_EN on→off e latch ativo, com serie pos-corte; CSVs
  `tests/manual/evidence/phase3-battery-{readback,postcut}-1.6.0-20261105.csv`.
  USB permaneceu conectado para descoberta do IP; sem aceite bateria-only.
  A serie adicional `tests/manual/evidence/phase3-battery-latch-1.6.0-20261105.csv`
  traz 180/180 amostras com latch ativo; intervalo entre series nao permite
  afirmar 5 minutos continuos sem observacao.
  `tests/manual/evidence/phase3-battery-latch-contiguous-1.6.0-20261105.csv`
  cobre 301 pontos/300 s continuos com latch ativo; ainda com USB ligado.
  Netdiag TCP loopback 1 falhou/80 funcionou depois do cooldown; screenshots
  HTTP sequenciais mantiveram PSRAM estavel apos reserva estatica inicial.
  Dados e limites em `docs/OS-PHASE3-BASELINE.pt-BR.md`; BMPs ficam fora do repo.
  Playback na mesma imagem: serie de 60 amostras a 1 Hz em
  `tests/manual/evidence/phase3-music-playback-1.6.0-20261105.csv` mostrou
  progresso monotono sem falha de decoder; apos pause/resume uma consulta
  `music.status` perdeu resposta, embora consultas subsequentes e uptime
  permanecessem normais. Player fechado; investigar antes de repetir ciclos.
  Com USB removida pelo operador, `tests/manual/evidence/phase3-battery-only-release-1.6.0-20261105.csv`
  mostra 60 pontos a 1 Hz com bateria-only e latch ja liberado na primeira
  amostra. Poweroff local de uma tentativa foi fisicamente confirmado pelo
  operador; o canario descartavel `/data/phase3-poweroff-canary-20261105.txt`
  (31 B, CRC32 837892956) foi relido apos relight em boot normal. Primeira
  consulta serial apos cada reconexao USB nao respondeu; HTTP e a segunda
  consulta responderam. Ver limites no baseline antes de ampliar testes.
  Boot sem SD na imagem `39953bf` falhou no `sd_mount` com ESP_ERR_TIMEOUT e
  ESP_ERROR_CHECK/abort; automatic reboot loop levou o journal a 65
  interrupcoes e safe mode. Inserir SD religou inesperadamente. Recuperacao
  com SD montado, canario legivel, um clear de safe mode persistido e reset
  controlado resultou em boot normal (`sd_mount=ESP_OK`, checkpoint OK).
  Logs brutos privados em `/tmp/opencode/phase3-{boot-no-sd,sd-restored-boot}-20261105.log`;
  nao repetir falha fisica SD/NVS sem controle de um unico boot. Decisao
  posterior do operador: SD e disco obrigatorio; nao iniciar/reiniciar ao
  faltar cartao e consequencia aceita, nao defeito/bloqueio. Opcional no
  futuro: tela de erro explicita antes da UI normal (atualmente apos mount).
  Aceite operacional posterior do operador cobre os contratos/recursos
  implementados no uso pessoal observado; nao transforma os testes historicos
  em medicoes completas nem explica perda pontual de resposta serial.
  Fase 3 fica active para aceite tecnico integral e medidas dirigidas,
  sem bloquear apps simples. Ver baseline para limites das evidencias.
  `test_ssh_task_alloc_contract.py` localiza a linha exata da tabela SSH para
  conferir sua stack em PSRAM; mencoes incidentais ao arquivo neste indice
  nao podem substituir a entrada de modulo.
- `docs/OS-PHASE4-THREAT-MODEL.pt-BR.md` registra a Fase 4 documental: ativos,
  superficie LAN (`apps/screenshot/screenshot_server.cpp`), USB Serial-JTAG
  (`apps/serial/cyberdeck_serial_bridge.cpp`), credenciais SD
  (`apps/wifi/wifi_storage.cpp`, `apps/ssh/ssh_client.cpp`), configuracao efetiva
  local (`sdkconfig`) e particionamento (`partitions.csv`). Compara confinamento
  e grants cooperativos com controles de autenticacao/isolamento ausentes;
  decisao do operador em 05/11/2026: LAN controlada, acesso fisico fora do
  adversario e USB local suficiente; riscos de HTTP sem auth/TLS, Wi-Fi em
  claro no SD e boot/criptografia desativados aceitos nesse escopo. `sdkconfig`
  e `partitions.csv` mostram controles desativados e `factory` unico; leitura
  eFuse somente leitura confirma Secure Boot e flash encryption desativados,
  separada do readback da imagem `39953bf`/`1.6.0`. Reset posterior:
  `sd_mount=ESP_OK`, checkpoint persistido, `boot_ready=1`, sys.info normal.
  Evidencias eFuse/log bruto privadas em `/tmp/opencode/phase4-*`; nenhum
  firmware/eFuse alterado. Fase 4/OS-TAB5-06 concluidos no escopo pessoal
  aprovado: um operador, apps simples confiaveis, uso intermitente e LAN
  controlada, sem alegar protecao contra peers LAN/acesso fisico ou fechar
  os gates tecnicos pendentes da Fase 3. Chat com IA exige revisao propria
  de dados enviados, credenciais e conectividade.
- `docs/OS-IMPLEMENTATION-DASHBOARD.html` e a visualizacao estatica em HTML/CSS/JS
  local: os itens de `const dashboard` representam os checkboxes das Fases 0-5
  do plano, recortes da Fase 1 e criterios OS-TAB5-01..08. Barras e totais sao
  derivados dos estados `done/active/todo`; atualizar o arquivo junto com plano,
  requisitos e evidencias. `test_os_dashboard_contract.py` reconcilia contagem e
  estado concluido dos checkboxes de cada fase, IDs dos criterios e links locais;
  o Makefile o inclui no agregado host e verifica também a paridade dos três
  recortes com `OS-TAB5-REQUIREMENTS.pt-BR.md`. A fase `active` recebe destaque visual
  e seus itens iniciam expandidos. Recortes documentados nao equivalem a aceite
  fisico.
- `docs/OS-TAB5-REQUIREMENTS.pt-BR.md` registra os tres recortes da Fase 1:
  inventario de
  criticidade extraido de `main/app_main.cpp`, `cyberdeck_system_apps.cpp` e
  `cyberdeck_shell_app.cpp`; requisitos OS-TAB5-BOOT-01/02,
  OS-TAB5-CONSOLE-01 e OS-TAB5-SERIAL-01 com precondicao, observavel, falha,
  dono e links para testes host/roteiro Serial-JTAG. O segundo recorte mapeia
  Wi-Fi/SSH/screenshot/time sync, BLE, editor, netdiag, player e demo; o teste
  comportamental em `test_app_runtime.cpp` protege a admissao de demo e da
  dependencia da shell pelo serial sem ativar editor foreground. O Recorte 3
  cobre display/IMU/teclado, bateria/GET /battery, screen-off, SD/storage e
  poweroff, com donos, falhas e gates seguros: nao autoriza corte fisico ou
  retirada de SD. A Fase 1 foi concluida documentalmente com matriz de
  criticidade, cenarios/recuperacao, ledger de timeouts e tabela de formatos.
  As arquiteturas PT/EN ganharam matriz de responsabilidades. Gates fisicos e
  compatibilidade integrada permanecem nas fases 3/5. Nenhum firmware mudou.
- `components/m5stack_tab5/` é o BSP vendored do único alvo; sua API é
  documentação upstream/gerada e não o SDK de aplicações.

`AGENTS.md` documenta o procedimento operacional para agentes validarem o
firmware no dispositivo pela ponte USB Serial-JTAG, usando a CLI, comandos de
UI, `term.dump`, `ui.dump`, `screen.dump` e coleta de evidencias. `term.dump` é
a API preferencial para recuperar e validar texto/retorno após ações como
`ui.type`, por ser mais rápida e objetiva que screenshot/OCR; `ui.dump` fica
para estrutura/estado de widgets e `screen.dump`/screenshot para validação
visual. O roteiro executavel detalhado fica em
`tests/manual/serial-bridge-validation.pt-BR.md`.

## Boot do terminal

O export worker da pesquisa Wi-Fi em `cyberdeck_ui.cpp` é explicitamente
app-lifetime: filas bounded de capacidade 1 e task persistem entre
`cyberdeck_ui_deinit()`/`init()`, e a task não mantém ponteiros de UI. Um job só
é liberado ao worker após commit; o worker executa a persistência com stack de
8192 bytes, limpa payload/path antes de publicar completion e mantém o resultado
na fila bounded até o pump da UI voltar. O gate busy impede aceitar outro job
enquanto a completion aguarda consumo; resultados são aplicados ao controller
por token, inclusive após reinit. Falhas defensivas de gate/queue usam um token
de falha bounded, e o pump encerra a admissão via controller antes de liberar busy;
apenas tokens atuais geram mensagem visível. Confirmação repetida enquanto há
export ativo é rejeitada sem substituir a confirmação existente. Falha de criação da task deixa as filas
process-lifetime reutilizáveis e rejeita o export como indisponível; não reduz a
stack para contornar falta de heap. Strings temporárias do port são zeradas após
admissão, inclusive falhas, e buffers do job são zerados pelo worker.

`components/cyberdeck/src/platform/display/cyberdeck_ui.cpp` limpa o scrollback
durante a inicialização sem acrescentar banner; o prompt e as demais saídas
continuam sendo renderizados pelos fluxos existentes.

## Coordenacao de I/O SD (Stage 1)

- `test_wifi_audit_persistence.cpp` mantém o rename retido até observar a
  conclusão do enqueue concorrente (watchdog de 5 s), exigindo
  `rejected_queue_full`. Evita confundir startup da thread com execução do
  enqueue, fonte de flakiness no agregado com coverage; produção Wi-Fi intacta.
  Também cobre erros de inspeção dos sidecars e falha de unlink durante recovery,
  exigindo fail-closed sem escrita; `test_wifi_survey.cpp` cobre desempates de
  ordenação por BSSID/canal e lote de callback nulo sem alterar amostras.
  Resultados focados atuais e limites globais constam em
  `tests/host/keymap/wifi_survey_traceability.md`.

- As fixtures de `test_shell_session.cpp` e `test_shell_app.cpp` vinculam um
  coordenador OPEN por host. Regressões comportamentais exigem rejeição de
  `cd` em CLOSING e `touch` em CLOSED, cwd preservado e zero leases; o teste
  da aplicação também exige que stop/start do console não reabra o gate.
  `cat_io_traceability.md` registra TEST-FIXTURES-04/05. Isto não comprova
  quiescência global nem autoriza corte físico.

- `components/cyberdeck/include/platform/storage/cyberdeck_sd_io_coordinator.h`
  e `src/platform/storage/cyberdeck_sd_io_coordinator.cpp` fornecem leases
  move-only RAII READ/WRITE e gate OPEN/CLOSING/CLOSED. `begin_close` bloqueia
  novas admissoes; `drain` espera pelo zero de leases ate deadline monotonico
  fora da secao critica; timeout mantem o gate em CLOSING e as leases ativas.
  O dono pode reabrir somente enquanto CLOSING.
- O grant de portal (`portal_grant`/`portal_operation`, `issue_portal_grant`,
  `revoke_and_drain`, `k_max_live_portal_grants`, `k_portal_grant_drain_timeout`)
  e a unica admissao de SD com o coordenador CLOSED. E opaco e move-only (sem
  copia, sem getter de owner/generation), emitido sob mutex somente quando o
  fence owner e o mesmo que drenou, `active_leases()==0`, o estado e CLOSED e o
  mount esta presente; caso contrario devolve `not_owner`, `not_drained`,
  `mount_unavailable`, `revoked`, `already_active` ou `generation_exhausted`.
  `acquire_operation` e a operacao em si falham em modo fechado/revogado, sem
  tocar o VFS. A revogacao fecha a admissao antes de esperar as operacoes em
  voo, e `timed_out` deixa a geracao aposentada (retry e recusa tipada), sem
  reabrir o volume: o caminho de EXIT precisa reiniciar o aparelho. `reopen`
  nao ressuscita grant algum; `acquire_global` continua vazio em CLOSED.
- A revogacao e **sticky por ativacao**: depois de `revoke_and_drain`
  (`drained`), de um `timed_out` ou do abandono do grant, `issue_portal_grant`
  com o mesmo fence owner devolve `portal_grant_status::revoked` para sempre
  nesse objeto; o flag nao e limpo pelo cleanup das operacoes em voo, pela
  destruicao do grant, por falha de mount nem por
  `record_persistence_failure`. So um coordenador novo (reboot) volta a emitir.
  `release()` limpo continua nao terminal, e a reemissao depois dele e `ok`
  (controle negativo contra sobre-aplicacao).
- `portal_grant_authorized(const portal_grant&)` expoe apenas um `bool`: informa
  se o grant pertence ao coordenador vinculado em `bind_global`. O grant segue
  sem getters de owner/generation, sem conversao para inteiro, sem
  serializacao e sem `coordinator*` na API publica.
- `main/app_main.cpp` possui a unica instancia do coordinator durante a vida do
  processo e a injeta na recuperacao de sidecars, na UI, no shell local e no
  runtime de apps/editor. O editor adquire READ para open e uma unica WRITE para
  toda a transacao de save; a recuperacao de sidecars usa WRITE durante toda a
  operacao. Todas as operacoes sincronas do shell local que acessam caminhos SD
  (`ls`, `cd`, `touch`, `mkdir`, `rm`, `rmdir`) adquirem leases antes de
  qualquer I/O e as mantêm durante a operacao; `cat` e executado pelo worker
  assincrono e usa READ lease por request quando o coordinator compartilhado e
  injetado pela UI. Stage 1 inclui as operacoes sincronas locais do shell (nao
  cat), a transacao de leitura/save do editor e a recuperacao de boot. A
  integracao READ do cat tem evidencia estrutural parcial; lifecycle/fence
  global permanece aberto.
- `tests/host/keymap/test_sd_io_coordinator.cpp` cobre o contrato de leases/gate
  e o grant de portal: `static_assert` de nao-copiavel (grant e operation),
  recusa em OPEN/CLOSING/`timed_out`/sem mount/fence owner errado, emissao
  apenas em CLOSED pos-drain, cardinalidade derivada de
  `k_max_live_portal_grants`, reissue so apos release, moved-from inerte,
  grant estrangeiro/reusado recusado, revogacao que fecha admissao antes de
  esperar a operacao e `reopen` que nunca ressuscita o grant; cobre tambem a
  revogacao sticky (apos `drained`, `timed_out` e abandono o issue devolve
  `revoked`, mesmo com `record_persistence_failure`) e a emissao por uma
  instancia nova enquanto a antiga continua recusando.
  `test_sd_io_integration_contract.py` verifica a integracao e injecao. Os casos
  de gate fechado para `ls`, `cd` e `cat` ficam em `test_local_shell.cpp`.
  `test_ssh_output_gap.py` e `test_prompt_behavior.py` incluem ajustes de link
  do harness para o coordinator.
- Exclusoes explicitas do Stage 1: escritores async globais, event log,
  WiFi/audit, Serial/global `vprintf`, SSH, leitores (incluindo
  screenshot) e outros caminhos assincronos. Sync global, unmount e poweroff
  tambem estao fora; o coordinator nao e um guard global.

Para tarefas que envolvam `idf.py` ou outros recursos do ESP-IDF, o arquivo
`AGENTS.md` tambem orienta usar `IDF_PATH` para localizar o diretorio padrao
do IDF na maquina e carregar o ambiente quando necessario.

## Pontos de entrada e fluxo de boot

| Ponto | Arquivo | Responsabilidade |
| --- | --- | --- |
| `app_main()` | `main/app_main.cpp` | Inicializa NVS/recovery antes do SD para conhecer safe mode; no boot normal alimenta e conecta ESP-Hosted antes de montar SD, usando mount BSP com init/deinit no-op para slot 0 enquanto Hosted possui SDMMC slot 1. Em safe mode pula Hosted. `HOSTED_DIAG` registra timestamps, resultado e duração da preparação Hosted, mount SD e inicialização da proteção de bateria, sem dados de credenciais. Depois recupera sidecars, inicia log, display/LVGL, IMU/UI, proteção de tela, bateria, teclado e supervisor. A admissão de comandos do runtime fica fechada antes da exposição da UI e abre após startup/checkpoint. Falhas da plataforma ou da superfície essencial preservam boot pendente; falhas apenas em serviços opcionais são registradas, mas não bloqueiam checkpoint. |
| `cyberdeck_system_apps_start()` | `components/cyberdeck/src/apps/system/cyberdeck_system_apps.cpp` | Tenta iniciar todos os apps; recovery considera pronto quando `cyberdeck.shell` e `cyberdeck.serial` estão `running`. Falhas de Wi-Fi/Bluetooth/time sync/screenshot/editor/netdiag/music são persistidas/logadas e deixam estado degradado sem impedir checkpoint, desde que shell/Serial-JTAG estejam operacionais. O serviço BLE não é idempotente: se `nimble_port_init()` falhar parcialmente, o runtime não repete a inicialização no mesmo boot. Falha de init BLE registra heap interno livre/bloco maior e retorna erro, sem assert/retry automático. Dependências ainda podem fazer um app essencial falhar e manter boot pendente. Contratos: `test_phase10_contract.py::test_optional_service_failures_do_not_block_essential_checkpoint`, `test_system_apps_contract.py` e `test_ble_integration_contract.py`. |
| `cyberdeck_ui_init()` | `components/cyberdeck/src/platform/display/cyberdeck_ui.cpp` | Compoe a tela TUI, registra callbacks/timers e inicializa os componentes visuais de header, terminal e teclado. |
| `runtime::execute_line()` startup fence | `components/cyberdeck/src/apps/runtime/cyberdeck_app_runtime.cpp` | Rejeita dispatch com `system startup in progress` enquanto `app_main` inicia apps. O flag atomic é desabilitado antes de UI/teclado e reabilitado depois do checkpoint, evitando que `app start`/comandos de apps concorram com `runtime::start_all()`. Cobertura comportamental em `test_app_runtime.cpp` e estrutural em `test_phase10_contract.py`. |
| `wifi_mgr_hosted_transport_prepare()` / `wifi_mgr_start()` | `components/cyberdeck/src/apps/wifi/wifi_mgr.cpp` | `hosted_transport_prepare` alimenta o C6, aguarda 500 ms e inicializa/conecta Hosted antes do SD; `wifi_mgr_start` reutiliza esse transporte e depois inicia Wi-Fi/reconexão. `HOSTED_DIAG` registra fases de rail, `esp_hosted_init`, `connect_to_slave`, `esp_wifi_init/start` e duração/resultado de `esp_wifi_set_config`, sem SSID/senha. `CONFIG_ESP_HOSTED_AUTO_CALL_INIT_BEFORE_APP_MAIN=n` evita init prematuro no constructor. |
| `bsp_display_start()` / `bsp_display_lcd_init()` | `components/m5stack_tab5/src/bsp_display.c` | Inicializa painel DSI/LVGL e touch. Em ESP32-P4, eleva a QoS de leitura (15/15) do DW-GDMA memory master usado no scanout DSI, mantendo write QoS em 0 e sem alterar clocks, backlight ou temporização do painel. Em SoCs com `SOC_PSRAM_DMA_CAPABLE`, buffers de desenho e rotação SW usam PSRAM com capability DMA; demais SoCs preservam o allocator DMA padrão. Telemetria registra memória livre/maior bloco compatível, DMA e interna. Falha ao criar display limpa painel/PHY e encerra antes do touch; falha no touch remove display, limpa painel e desinicializa LVGL. `test_ble_integration_contract.py` cobre a integração e a prioridade de leitura. |
| Overlay `esp_lvgl_port` 2.9.0 | `components/esp_lvgl_port/src/lvgl9/esp_lvgl_port_disp.c` | `main/idf_component.yml` fixa a versão de registry `^2` mas substitui o componente gerenciado via `override_path`. O cleanup do `lvgl_port_add_disp_priv` marca explicitamente falhas de alocação, tolera contexto nulo, remove display parcial e libera buffers/semáforos antes de retornar `NULL`. Com DSI cache-safe: contexto em RAM interna, callback em IRAM sinaliza semáforo, `lv_disp_flush_ready` acontece fora da ISR; falha de registro limpa display. O build do IDF seleciona o arquivo local (ver `build/build.ninja`). |
| `screenshot_server_init()` / `screenshot_server_start()` / `screenshot_server_stop()` | `components/cyberdeck/src/apps/screenshot/screenshot_server.cpp` | Lifecycle do servidor HTTP por task proprietária, com fila bounded de snapshots/comando, handshake de prontidão, join/quiescência antes de `httpd_stop()` e quarentena fail-safe em timeout. |
| `tab5_keyboard_init()` | `components/cyberdeck/src/platform/input/tab5_keyboard.cpp` | Inicia a task do teclado fisico e entrega eventos a `cyberdeck_keyboard_input`. |

### Persistência do recovery

`cyberdeck_recovery.cpp` serializa init, checkpoint, clear e gravação de erro
com um mutex de estado. Transições são preparadas numa cópia e só publicadas em
RAM após `nvs_commit`; falha de persistência mantém o estado anterior e marca a
persistência indisponível. `current()` retorna snapshot por valor. Falha de
leitura/abertura NVS seleciona safe mode. `clear_safe_mode` remove latch e
contador sem cancelar `boot_pending`, permitindo que um clear recebido durante
startup não invalide o `commit_ready` subsequente. `save_after_transition`
mantém **apenas uma** cópia integral de `state` (~2 KB por causa dos 16 slots de
app error): os campos `prior_safe/prior_pending/prior_interrupted` do journal e do
`HOSTED_DIAG` vêm de escalares capturados antes da transição. A segunda cópia
(`const state prior = s_state;`) somava ~2 KB na pilha do chamador e causou stack
protection fault na task `serial_brg` (8 KB) em `sys.safe_mode.clear`; por isso a
task serial opera com 16384 bytes e o caminho não materializa `state` local.
`test_recovery_stack_contract.py` pina os dois invariantes.
`test_recovery_runtime.cpp`
liga o adapter real a um fake NVS e cobre indisponibilidade fail-closed,
commit falho, concorrência clear/checkpoint e sobrevivência a reinit. O TU agora
é executado e coberto no host, removido da allowlist; a policy pura permanece em
`test_recovery_policy.cpp`.

The same adapter keeps a separate 2 KiB rolling diagnostic journal in the
`cyberdeck_rec/diag` NVS key (1900 bytes, below the NVS single-blob limit), independent from SD/event-log availability. It
records the loaded blob and before/after `boot_begin`, `clear`, and `checkpoint`
state plus persistence results; `events.read` exports it as a distinct bounded
`recovery_log` payload. `test_recovery_runtime.cpp` covers NVS journal reinit and
bounded reads, while `test_term_dump_cli.py` covers reconstruction of the serial
frames. Use `python3 tools/cyberdeck_cli.py --port /dev/ttyACM0 events.read` to
capture both the SD text log and the NVS recovery journal without opening a
second serial reader. The journal is best-effort and never changes the recovery
state or blocks boot if its own NVS write fails; journal commit errors are logged
to UART. The CLI writes decoded payloads beneath
`<system temporary directory>/opencode/` (mode 0700), using
`cyberdeck-sd-event-log.txt` and `cyberdeck-recovery-journal.txt`.
Physical capture after flashing hash
`32ff8e16224d63e74f4eef3f7e899e1d667d5b817ddb8ca4a63b0399cbb4d802` showed two
boots with prior `safe=1,pending=0,interrupted=0`, followed by `boot_begin` and
`checkpoint`; no `clear` transition was recorded by the instrumented image.
`sys.info` remained safe mode with rising uptime. This proves the latch was
already present before those boots, but not which earlier actor set it. No
further clear/reset was sent; Hosted/app validation remains blocked. Code search
shows only `begin_boot` (sets after the three-interruption threshold) and
`clear_safe_mode` (explicit clear) mutate the latch; `commit_ready` does not.
The SD text log contains concatenated historical boots, so it cannot attribute
the current persisted value to a specific event.
The later clear command did return `cleared=true` and immediate `sys.info` showed
`safe_mode=false`, but its transition journal was not captured before reboot.
The next captured boot read `prior_safe=1,pending=1,interrupted=3` and completed
in safe mode. Therefore persistence/reversion remains unresolved; no further
clear or reset is authorized. `tools/cyberdeck_cli.py sys.safe_mode.clear` now
exposes the bridge's existing explicit command and has a host request-shape
assertion in `test_term_dump_cli.py`; running that CLI command changes device
NVS and requires explicit operator authorization.

Validação de 2026-10-23: `cyberdeck_system_apps_start()` agora separa sucesso da
superfície essencial (shell + Serial-JTAG) de falha em serviços opcionais;
todos os apps continuam sendo tentados e falhas permanecem registradas. Host
completo e cobertura CI passam (87.0% linhas / 94.8% funções / 59.0% branches;
73 cobertos / 15 allowlisted), build ESP-IDF 6.1 e poweroff link guard passam.
O flash de validação respondeu `safe_mode=true`; após um clear e reset
controlados, o boot normal alcançou checkpoint com shell/Serial-JTAG prontos,
apesar de Wi-Fi/Bluetooth degradados. Uma tentativa anterior emitiu comandos
antes do checkpoint do novo boot e a captura registrou HP WDT. Saved PCs apontam
para o handler de panic/stack guard do Core1, mas não identificam a task/origem.
O gate atômico em `runtime::execute_line` foi flashado e validado: aos 5 s,
comandos de app são rejeitados; após checkpoint explícito, `safe_mode=false`,
`interrupted_boots=0` e uptime crescente. `cyberdeck.music` iniciou e listou a
faixa esperada. Um único `music play 1` foi aceito pela ponte; a escrita serial
da consulta seguinte expirou, então o cenário foi interrompido sem repetir play.
Nenhum WDT/panic posterior consta na captura, mas o status final do player e
áudio audível não foram confirmados. Não atribuir a falha de serial ao player;
Hosted RPC TX falhava e Wi-Fi/Bluetooth estavam degradados. Host/TSan/coverage/
build passam. Ver capturas e hashes em `docs/03-audio-player-plan.pt-BR.md`.

Ordem relevante de inicializacao:

1. `nvs_flash_init()` e `cyberdeck_recovery::init()` para decidir safe mode.
2. Fora do safe mode, `wifi_mgr_hosted_transport_prepare()` inicializa Hosted/C6.
3. Montagem SD: `bsp_sdcard_mount_hosted()` com Hosted ativo; mount comum no safe mode.
4. `bsp_sdcard_get_handle()` e recuperacao de sidecars; entao `event_log_init()`.
5. `bsp_display_start()`.
6. Sob lock do display: `imu_reader_start()`, `cyberdeck_ui_init()` e `screen_off_init()`.
7. Apos liberar o display: `battery_protection_start()`; o adaptador inicializa o reader INA226 sensor-only e falha apenas gera log.
8. Callback do teclado, `tab5_keyboard_init()` e brilho.
9. `screenshot_server_init()`, callback de estado do screenshot e `wifi_mgr_start()`.
10. O recovery confirma prontidao somente apos toda a ordem acima; em safe mode
   apenas event log, shell e Serial-JTAG sao iniciados.

## Funcionalidades

### Lifecycle Wi-Fi (Etapa 5)

Owner SD do portal (NEG-OWNER-WIFI-01..04): `wifi_mgr_quiesce_sd_for_portal(timeout_ms)`
(hook interno; nao exposto por HTTP/serial/UI) delega o estado sticky ao núcleo
compartilhado `portal_predrain` em `cyberdeck_wifi_persistence_coordinator.{h,cpp}`.
`begin(epoch)` publica a baseline antes do fence; `fenced()` bloqueia novos produtores (`on_got_ip` nao enfileira,
`wifi_mgr_connect` recusa) e impede `rollback()` do worker durante o handoff
(fila pendente preservada, credenciais nao apagadas). O drain roda sob o
`s_wifi_event_mutex` existente: com o mutex tomado os pumps de producer/persist
nao estao ativos e a funcao pura `evaluate_portal_handoff` decide
`clean`/`draining`/`network_changed` a partir de pending de producer/persist/
retry/queue, retry armado e epoca de associacao/IP; `s_network_epoch` e
incrementado em STA_CONNECTED/GOT_IP/LOST_IP/DISCONNECTED e qualquer mudanca
durante o handoff marca `portal_predrain::network_changed()` e devolve
`ESP_ERR_INVALID_STATE` (nunca ACTIVE). Sem pending e com epoca estavel a funcao
marca `portal_predrain::pumps_allowed()==false` sob o mesmo lock (só entao `wifi_storage_*`
recusa writes com `ESP_ERR_INVALID_STATE`, embora o drain anterior ainda possa
gravar); timeout devolve `ESP_ERR_TIMEOUT`. Nunca chama `wifi_mgr_stop`, nao
desliga radio/Hosted e nao limpa credenciais; a fila nao e zerada sem ACK.
Opcao B1 (NEG-WIFI-B1-01..03; substitui o admission/capability da Opcao A,
removido): durante o gate SD **OPEN**, `wifi_mgr_quiesce_sd_for_portal` publica
`portal_predrain::begin` sob o mesmo `s_wifi_event_mutex` dos produtores e sela a
janela fila-vazia->`begin_close` com o fence + epoca; `on_connected` (STA_CONNECTED),
`on_got_ip`, reconnect/`wifi_mgr_connect` e `on_retry_timer` sao cercados
(apos o fence so registram `network_changed`, nunca enfileiram save).
O `wifi_event_worker` existente continua drenando producer/persist/retry ate
ACK/zero pending; `on_retry_timer` tambem e gated por `portal_predrain::pumps_allowed()`
(so os pumps/retry de persistencia congelam) e `on_connected`/`on_got_ip`/
`wifi_mgr_connect`/`rollback` sao cercados pelo fence. Leitura fora do lock e
apenas hint: `rollback()` e `on_retry_timer()` rechecam fence/freeze e a
pendencia **sob `s_wifi_event_mutex`** imediatamente antes de mutar o estado
(um freeze publicado durante a espera vence a checagem externa), e os pumps
producer/persist so rodam no mesmo lock com `!frozen`; `on_got_ip`/`on_connected`
e `disconnect` ja checam dentro do lock. Quando
`portal_predrain::observe` (decisor `evaluate_portal_handoff`, connected/IP,
epoch e pending snapshot sob o mutex) da `clean`, o helper congela sticky e
**so os pumps** de persistencia param — scan, SNTP, notify, estado e
radio/net_worker continuam. O freeze é **sticky durante cada ativação**: nenhuma
chamada de predrain o zera; somente o ACK explícito de saída após HTTP parado
e SD reaberto permite `resume_after_portal`. A primeira chamada grava `fenced_epoch` e sela a janela
fila-vazia->close, e chamadas repetidas
retornam `clean` somente com a mesma epoca e sem pending (caso contrario
`ESP_ERR_INVALID_STATE`/network-changed), sem esperar e sem descongelar. Erro/
timeout preserva pending, mantem o fence e devolve
`ESP_ERR_TIMEOUT`/`ESP_ERR_INVALID_STATE` (sem freeze/grant). `wifi_storage_*` usa apenas leases comuns do coordenador SD: com
o gate CLOSING/CLOSED, mount/read/write do sink **e** de qualquer caller externo
sao negados (sem excecao por caller); `wifi_mgr_portal_external_sd_writes_blocked`
consulta `cyberdeck_sd_io::global_fenced()`. Nao ha `wifi_mgr_stop`, teardown de
radio/Hosted nem wipe de credenciais. O consumidor de portal/ACTIVE
(`NEG-WIFI-B1-04`) nao existe: **ACTIVE permanece BLOQUEADO** e nao ha claim de
isolamento fisico completo. O núcleo compartilhado é exercitado junto ao
`persistence_coordinator` real em `test_wifi_persistence_coordination.cpp`:
barreira mantém o sink em voo sob o mutex enquanto o predrain aguarda, provando
ACK/zero pending antes do freeze (`TEST-PORTAL-WIFI-COORD-SEAM-01`); regressões
preservam falha com retry pending (`...-01`), epoch sticky (`...-03`) e deadline
de ticks com wrap (`...-04`). Isso não executa o TU ESP/FreeRTOS
`wifi_mgr.cpp`, APIs de rádio ou binding do handoff.

`wifi_mgr_start()`/`wifi_mgr_stop(timeout_ms)` em
`components/cyberdeck/src/apps/wifi/wifi_mgr.cpp` delega ao seam único `cyberdeck_wifi_lifecycle::lifecycle`, conduzido pelos runners puros `cyberdeck_wifi_stop_runner` e `cyberdeck_wifi_start_runner`; o manager monta portas sem duplicar a sequência. Stop preserva deadline compartilhado e retry por fase provada. Start/rollback usa `k_max_budget_ms` (10.000 ms) para esperas controladas, e rollback consome o saldo da mesma operação; timeout/erro retém recursos em quarentena, sem retry automático nem reboot. O settle do rail é cobrado; APIs Hosted/ESP sem timeout/ACK verificável ficam fora da alegação de prazo. `xQueueReset` é verificado antes de resume/notify; falha aborta sem sucesso/publicação. Os dois workers usam join cooperativo/quarentena; o system
app usa `stop_wifi()` com orçamento de 8000 ms. O bloco de invalidação
(tokens/timers/handlers) é IDEMPOTENTE e roda também no retry do stop, porque um
`wifi_mgr_start` que falhou no join deixa handlers/timers vivos. Qualquer
quarentena do stop/rollback publica a fase provada em `stop_pending`
(`worker_join_pending` no rollback e no join do stop, `listener_quiesce_pending`
depois do join provado) e o stop só grava `s_started = false` no caminho de
sucesso, imediatamente antes de `lifecycle = stopped`. W-retry (2026-11-29): o stop
normal tem UM deadline global (`remaining_ms` sobre `esp_timer_get_time`) que
cobre o join dos workers (sem display lock) e o `listeners().quiesce_dispatch()`
com o saldo restante (hook `listener_now_us` = `esp_timer_get_time`); os 4 slots
do registry, o `state_listener_mutex` e a `state_callback_queue` são RETIDOS
(nunca há `listeners().reset()` no stop/rollback) e nenhum teardown/wipe roda
antes do ACK. Falha registra a fase provada em `stop_pending`
(`worker_join_pending` quando o join não fechou, `listener_quiesce_pending`
quando o join já foi provado), mantém `lifecycle=quarantined` e devolve
`ESP_ERR_TIMEOUT` (nunca `stopped`); um novo stop bounded retoma só essa fase
(quarentena sem fase = TIMEOUT) e o retry com o join provado não repete o join.
`wifi_mgr_start` descarta o snapshot coalescido (`xQueueReset`) antes de reabrir
a admissão após radio/workers prontos, sem re-registro (os slots sobreviveram);
falha do reset/resume aborta pelo start runner, sem notify/OK. Snapshot antigo não é entregue no
restart. Start em `stopping`/`quarantined` segue negado. Cobertura:
`test_wifi_state_callback_remove_contract.py` (registry/UI fail-closed) e os
harnesses `test_wifi_stop_runner`/`test_wifi_start_runner` (TUs reais + seam).
O contrato estrutural fica em
`tests/host/keymap/test_wifi_mgr_lifecycle_contract.py` e é integrado ao
Makefile host. Seus cenários `TEST-DIAG-WIFI-*` verificam que logs de
instrumentação cercam as chamadas existentes de Hosted/Wi-Fi, preservam
resultado/duração, não duplicam chamadas e não mencionam credenciais.
`tests/host/keymap/test_boot_sequence.py` cobre `TEST-DIAG-BOOT-*`: ordem dos
marcadores de boot em torno de Hosted, mount SD e bateria, incluindo a política
não fatal já existente para falha de inicialização da proteção.

Esta entrada supersede o recorte histórico da tabela de Wi-Fi: o stop público
e o teardown simétrico dos dois workers já estão implementados; timeout não
destrói recursos potencialmente usados.

### UI e terminal

### Completacao por Tab do shell local (entregue em fw 1.18.2)

Requisitos `REQ-TAB-01..05` / `AC-*` correspondentes, implementados em quatro
pecas:

- `components/cyberdeck/include/apps/shell/cyberdeck_shell_completion.h`
  (header-only, puro): `token_at` (token sob o cursor), `classify` (verbo x
  caminho), `command_accepts_path`/`kPathCommands` (cd/ls/cat/touch/mkdir/rm/
  rmdir; `cd` com `path_mode::directory_only`), `resolve_virtual_directory`
  (cwd virtual, `.`/`..` com clamp na raiz, `/sdcard` recusado),
  `match_commands`, `common_prefix`, `apply` e `format_candidates`. Regras:
  zero candidatos preservam a linha, 1 completa (diretorio ganha `/`), varios
  inserem o prefixo comum, o segundo Tab (`list_requested`) apenas lista e um
  conjunto truncado nunca estreita o token (exceção deliberada: um único
  candidato real completa mesmo com varredura truncada, sem ambiguidade).
  Limites: 64 candidatos, 128 B por
  nome, 256 B por token/diretorio, 512 entradas varridas, linha de lista 64 B.
  Header-only de proposito: `SHELL_SESSION_MIG_OBJS`/`SHELL_APP_MIG_OBJS` sao
  fixados por `tests/host/keymap/incremental_final_baseline.json` e nao podem
  ganhar TUs (mesmo motivo de `cyberdeck_shell_help.h`).
- `components/cyberdeck/src/apps/shell/cyberdeck_shell_completion_scan.cpp`:
  unica parte com I/O. Enumera um diretorio virtual com
  `cyberdeck_local_shell_opendir` (confinamento, `O_NOFOLLOW`), acrescenta as
  entradas estaticas da raiz virtual (`apps/data/dev/tmp/system`, `null` em
  `/dev`), exclui nomes com espaco/controle (o tokenizador nao tem aspas),
  ocultos apenas com prefixo `.`, symlinks e especiais, ordena, deduplica e
  trunca.
- `components/cyberdeck/include/apps/shell/cyberdeck_completion_worker.h` +
  `src/apps/shell/cyberdeck_completion_worker.cpp`: worker FreeRTOS com fila
  bounded de 4, stack 8192, lease READ do `cyberdeck_sd_io` por varredura e
  entrega agendada pela porta de plataforma
  `platform/display/cyberdeck_ui_post::post` (o TU de app nao inclui LVGL nem
  `esp_lvgl_port`, requisito de TEST-WM-05). Teardown invalida callbacks ja
   enfileirados e faz join; o lease e o que mantem a varredura segura durante o
   fechamento do SD (nenhum stage novo no poweroff). `pause_for_portal`
   fecha a admissão e faz join limitado sem aplicar o shutdown permanente de
   `quiesce`; `start` e `enqueue` recusam enquanto pausado (com segunda
   checagem sob mutex). `resume_after_portal` só libera a pausa quando task,
   fila e callback estão ausentes e o gate SD normal voltou; a UI ainda deve
   reiniciar o worker. O binding de produção desse par ainda está pendente.
- `components/cyberdeck/include/platform/display/cyberdeck_ui_post.h` +
  `src/platform/display/cyberdeck_ui_post.cpp`: porta estreita de despacho para a
  task do display. A interface nao expoe tipo LVGL (`callback` + payload opaco) e
  a implementacao e a unica superficie com `lv_async_call` +
  `lvgl_port_task_wake` para entrega assincrona: agenda primeiro, acorda depois;
  recusa reporta falha antes de qualquer wake e mantem a posse do payload com o
  chamador. O objeto e compilado no host com `tests/host/keymap/shim/full`, logo
  a TU nova fica coberta pelo `tools/coverage_scope_guard.py` sem allowlist.
- `cyberdeck_shell_session.{h,cpp}`: porta `host::completion_scan_async`
  (default false), `begin_completion`/`apply_completion_result`, cache por
  (linha, cursor) para o segundo Tab, token monotônico global que descarta
  resultado de outra sessao, replay e linha editada; `key::next_tab` completa
  apenas no `MENU` e insere `\t` literal em SSH/senha/host key; o Tab fisico
  (`insert_physical_text` com `'\t'` unico) segue a mesma regra;
  `completion_allowed()` exige MENU, Wi-Fi `IDLE`, sem posse BLE e sem
  confirmacao de poweroff. `shell_commands()` virou a fonte unica do inventario
  (catalogo de help + manifests, sem duplicatas) consumida tambem por
  `help_text()`.
- `cyberdeck_edit_line.{h,cpp}`: nova `set_line(text,len,cursor)` tudo-ou-nada
  para reescrever o token no lugar.
- `cyberdeck_ui.cpp`: `on_completion_result`, override
  `completion_scan_async`, `s_completion_worker_ready`, bind do coordenador SD,
  start no init junto do `cat_worker` e teardown em
  `destroy_ui_resource_handles`.

Testes: `tests/host/keymap/test_shell_completion.cpp` (alvo
`test_shell_completion`) cobre a parte pura (inclusive cursor no meio do token,
posicao de verbo com espaco a esquerda, caminho absoluto apos opcao, limites
token/nome/diretorio nos dois lados da borda e a fronteira do truncamento), a
varredura real em fixture (files/dirs/ocultos/nome com espaco/symlink/namespaces/
`cd`/truncamento), `set_line`, a metade host do worker (recusa fail-closed) e a
porta `cyberdeck_ui_post` executada contra o shim completo de LVGL (call
enfileirado com o payload opaco intacto, wake somente apos agendamento aceito,
recusa sem entrada na fila, sem wake e sem execucao inline, callback nulo
recusado); os TUs do worker e da porta sao compilados por este alvo, o que os
mantem no escopo do `tools/coverage_scope_guard.py`, mesmo criterio do
`cyberdeck_cat_worker.cpp`;
`test_shell_session.cpp` cobre sequencia de Tab, segundo Tab, zero candidatos,
caminho pela porta assincrona com `directory_only`, token stale/replay/linha
editada, porta recusando, resultado truncado, cache/reenumeracao, cursor no
meio e isolamento SSH/senha/Wi-Fi/BLE (Tab fisico e virtual);
`test_shell_completion_worker_contract.py` pina o corpo ESP_PLATFORM do worker
(lease READ antes da varredura, recusa sem lease, fila nao bloqueante com
token/bounds, entrega gated por ciclo de vida agendada pela porta, join bounded
antes de liberar a fila, wiring de start/teardown/bind da UI) e a fronteira da
porta (ordem agendamento -> wake, recusa sem wake, payload nunca liberado pela
porta, header sem tipos de plataforma, worker sem `lv_*`/`esp_lvgl_port`), com
mutacoes que precisam falhar;
a paridade do inventario com o help e garantida por `test_shell_help` e pelo
`kLegacyHelpPinned` de `test_shell_session`. Roteiro fisico (Tab real e widget
virtual) permanece manual.

Seam do token fisico da tecla Tab (defeito medido no Tab5 1.18.1): o firmware
do teclado M5Stack A164 envia o NOME `"tab"` (3 bytes), nao o byte de controle
`0x09`, e `emit_event()` descartava qualquer string nao mapeada com mais de um
byte. Correcao: `tab5_keyboard_keys.cpp` ganhou a variante nomeada
`{"tab", 0, '\t', TAB5_KEY_CHAR}` (paridade com `{"\t"}`), e `emit_event()`
converte SOMENTE o token exato `"tab"` (`copy == 3 && strcmp(buf, "tab") == 0`)
no byte `'\t'` antes do callback; qualquer outro token `TAB5_KEY_CHAR` --
inclusive `"space"` -- segue entregue com os bytes crus e o mesmo `entry->ch`,
sem normalizacao de caractere, preservando o comportamento anterior. Assim a UI
recebe um unico `'\t'` e a rota ja testada `insert_physical_text("\t",1)`
dispara a completacao (em SSH/senha o mesmo byte continua literal). Cobertura:
`test_keymap.cpp` (alias `tab` -> tab char, paridade com `"\t"` e prova negativa
de que `"space"` mantem o mapeamento anterior) e
`test_keyboard_input_contract.py` (entrada `"tab"` na tabela, literal unico
`strcmp(buf, "tab")` e ausencia de normalizacao generica ou caso especial
`"space"`).


### Diagnóstico de rede (controller, adapters e app)

- `components/cyberdeck/include/apps/network/cyberdeck_netdiag_controller.h` e
  `src/apps/network/cyberdeck_netdiag_controller.cpp` definem o controller puro
  de orquestração `cyberdeck_netdiag::controller`: discriminant seleciona uma
   operação explícita DNS/TCP/HTTPS, valida apenas seus campos (inclusive URL
   HTTPS somente com autoridade, sem caminho) e despacha somente
  essa operação (TCP pode resolver o host como requisito interno; HTTPS não
  inicia DNS/TCP explícitos). Mantém token, admissão/rate limit, cancelamento
  lógico, grant revalidado por etapa, deadline por operação e publicação stale-safe.
  As portas de DNS/TCP/HTTPS/clock
  são injetadas. `cyberdeck_netdiag_dns_adapter.{h,cpp}` implementa a porta
  `resolve_ipv4` com uma única slot estática; submissão e resolução ocorrem no
  tcpip_thread, resultado inline/assíncrono é suportado, e timeout deixa a slot
  ocupada até callback tardio (ou reboot), sem liberar contexto ainda referenciado.
  O adapter aceita apenas IPv4 e não inicia operação HTTP/TCP. O
  `cyberdeck_netdiag_tcp_adapter.{h,cpp}` implementa `tcp_connect` com IPv4
  explícito, socket TCP não bloqueante, deadline monotônico, espera writable em
  fatias bounded, validação de `SO_ERROR` e fechamento local do descritor em
   todos os caminhos proprietários; não envia payload nem inicia HTTP/TLS. Ambos
   são usados pela integração runtime/app. REQ-ND-01..08.
   `tests/host/keymap/test_netdiag_controller.cpp` liga o TU real com portas
   determinísticas e ASan/UBSan para admissão, validação, rate limit, estágios,
   falhas, grant, cancelamento e snapshot; TEST-ND-01..04 verificam
   dispatch isolado por operação, sem tráfego de etapas implícitas.
   `test_netdiag_dns_adapter.cpp` liga o TU real do DNS
  com shims determinísticos apenas para tcpip/DNS/FreeRTOS/clock; cobre resultado
  inline/cache/async, callback inválido, enqueue failure, slot ocupado, timeout,
  retenção do contexto e callback tardio/race no limite via alvo focado
   `make test_netdiag_dns_adapter`, também executado no agregado.
   `test_netdiag_tcp_adapter.cpp` liga o TU real do adapter TCP e shima somente
   socket/fcntl/select/getsockopt/close/clock; cobre conexão imediata e
   não bloqueante, recusa, SO_ERROR, deadline, falhas de select, entrada inválida
    e ownership de close. Não prova rede real nem integração runtime.
    `cyberdeck_netdiag_https_adapter.{h,cpp}` implementa `https_head` com
    `esp_http_client` assíncrono sequencial; após cada `ESP_ERR_HTTP_EAGAIN`,
    cede uma vez ao scheduler via `vTaskDelay(1)` antes do próximo `perform`,
    sem chamadas concorrentes no mesmo handle. Mantém HEAD sem payload, CRT bundle,
   redirecionamento desabilitado, rejeição de corpo e deadline monotônico; não
   cancela concorrente nem faz fallback GET. Metadata de headers do ESP-IDF
    não tem limite rígido garantido. O adapter está integrado ao app e ao harness
     host. Os alvos focados de controller/DNS/TCP/HTTPS compilam os TUs reais com
     `--coverage` além de ASan/UBSan, para que os caminhos exercitados integrem
     o mesmo relatório gcovr do agregado. `test_netdiag_https_adapter.cpp` liga
     o TU real com shims determinísticos
    somente para HTTP-client/CRT-bundle/clock/FreeRTOS delay; cobre HEAD, URL/hostname,
    EAGAIN e delay único entre retries, EAGAIN para sucesso/deadline sem perform
    concorrente, redirect, 405 sem GET, body reject, erros e cleanup sob ASan/UBSan.
    `netdiag_traceability.md` rastreia TEST-ND-04/05 e registra os limites de
    cobertura/aceitação. `test_netdiag_app` executa harness comportamental real
    da app/runtime/controller/adapters (47 checks), incluindo timeout/reap e
    quarentena de restart; ainda não prova integração de rede/TLS real nem todos
    os caminhos de falha do runtime de plataforma. Scope guard exige app e os
    quatro TUs controller/adapters cobertos, sem allowlist; fixture negativa
    comprova falha quando falta o TU da app. O agregado executa o app harness
     antes de gcovr/guard. Com GCC/gcov 13.4 local, o agregado passa o mínimo
     de 59% branches (59,3%); o toolchain 15.2 mede branches de modo diferente.
      Os commits `dbe3a94` (`38916411814`) e `8e41338` (tentativa 2 de
       `38918012957`) passaram no Quality Gate remoto; não há registro de novas
       execuções para commits posteriores. `netdiag_traceability.md` registra
       a validação Serial-JTAG direcionada no Tab5 (status, DNS, TCP, HTTPS 200,
       405 final, `/head` funcional, redirect rejeitado, rate limit e
       cancelamento); uma captura serial posterior confirmou `Failed to verify
       certificate`/falha de handshake TLS e `https_failed` para certificado
       autoassinado. O certificado expirado continua inconclusivo (timeout);
       não houve captura de pacotes nem prova de todas as corridas de teardown.
    Metadata de headers não possui limite rígido garantido.
    `cyberdeck_netdiag_app.{h,cpp}` compõe o controller real com os três adapters
   e um worker por token. O comando conserva `app_grant()` opaco para revalidar
   autorização em cada etapa; o construtor aceita `application_platform` para
   substituir clock/adapters/task/wait sem duplicar a lógica de aplicação.
    Stop cancela logicamente e aguarda com timeout; timeout mantém worker,
    controller e contexto vivos, e bloqueia start/restart/operações até completion.
    Completion só libera o handle via `wait_worker` (join/reap) uma vez; stop
    pendente é finalizado antes de novo start, sem reset/restart inseguro.
     Registro permanece em `cyberdeck_system_apps.cpp`; manifest e comando
     `netdiag` são preservados.

## Player de áudio local (`music`)

- `components/cyberdeck/include/apps/music/cyberdeck_music_model.h` e
  `src/apps/music/cyberdeck_music_model.cpp` definem os limites bounded da fila
  (64 faixas, caminhos/títulos limitados, MP3 até 32 MiB), estados, seleção,
  progresso, seek, volume, shuffle/repeat e parser ID3v2.2–2.4 para título,
  artista e álbum (`TIT2`/`TT2`, `TPE1`/`TP1`, `TALB`/`TAL`; capacidade
  `k_max_album_bytes`). `decode_id3v2_text` — compartilhado pelo parser em
  memória e pelo leitor streaming — grava o texto no repertório real de `cyberdeck_font`
  (0x20–0x7E e 0xA0–0xFF): a saída é sempre UTF-8 válido, porque o LVGL
  (`CONFIG_LV_TXT_ENC_UTF8`) decodifica por codepoint e um byte Latin-1 cru
  seria lido como lead de 3 bytes e engoliria o caractere seguinte. Sequências
  UTF-8 válidas passam verbatim; ISO-8859-1 e UTF-16 são transcodificados para
  UTF-8; aspas/dashes tipográficos e ellipsis viram ASCII, U+00A0 vira espaço e
  o resto vira `?`, sempre respeitando `k_max_title_bytes`/`k_max_artist_bytes`/
  `k_max_album_bytes`, sem dividir sequência multi-byte e sem perder a terminação
  NUL. O parser preenche o struct bounded `metadata` (`title`/`artist`/`album`)
  por um scratch interno: os frames são decodificados fora de `out` e só
  publicados quando a tag inteira foi aceita, então uma tag rejeitada não deixa
  campo parcial (fail-closed). O framing é compartilhado pelos dois caminhos:
  `parse_id3v2_header` classifica o header de 10 bytes (`absent` quando não há
  `ID3`, `rejected` para tag truncada, versão fora de 2..4, revisão reservada
  `0xff`, syncsafe com bit `0x80`, acima do teto `k_id3_max_tag_bytes` ou com
  flags que deslocam o payload) e `parse_id3v2_frame_header` valida o header de
  frame (6 bytes em v2.2, 10 em v2.3/v2.4 com tamanho syncsafe em v2.4), rejeita
  tamanho 0 e classifica o frame como `title`/`artist`/`album`/`none`, expondo
  `flags_clear` para a rejeição de frame-alvo com flags. Todo o resto entre o
  último frame completo e o fim declarado da tag precisa ser zero: um resto menor
  que um frame header só é padding se for zero e um byte zero que encerra a área
  de frames só abre padding quando toda a área depois dele é zero — um byte
  não-zero em qualquer posição dessa área rejeita a tag inteira.
  Um frame presente e vazio limpa o campo; a
  sobrecarga `parse_id3v2(bytes, track&)` continua existindo e delega a ele,
  substituindo apenas os campos cujo frame está presente. Encoding 2 é UTF-16BE sem BOM,
  como define a ID3v2.4; encoding 1 lê o BOM (FF FE little-endian, FE FF
  big-endian) e usa little-endian quando ele falta. O mesmo validador/reencoder
  UTF-8 é exposto como `sanitize_display_text(source, dst, max)`, usado pelo
  scan no fallback de nome do arquivo (controles viram espaço, byte inválido
  vira `?` por maximal subpart, truncamento atômico e NUL final).
  `include/apps/music/cyberdeck_music_metadata.h` e
  `src/apps/music/cyberdeck_music_metadata.cpp` expõem
  `cyberdeck_music::read_metadata(fd, size, metadata&)`, extraído do player e
  compartilhado com o scan. As constantes do envelope ficam nesse header e são
  fonte única para os dois caminhos de leitura: `k_id3v2_header_bytes` (10),
  `k_id3_max_tag_bytes` (`1024 * 1024`, contando **header + payload**: um total
  igual ao teto é aceito e um byte acima é rejeitado inteiro) e
  `k_id3_read_window_bytes` (`2 * k_max_title_bytes + 4`, a maior leitura
  única). O leitor é streaming por offsets no **mesmo** `fd`: um `pread` de 10
  bytes no offset 0, header classificado por `parse_id3v2_header`, e iteração de
  frames com um `pread` de header por frame (`parse_id3v2_frame_header`), lendo
  `min(payload, janela)` apenas dos frames-alvo e pulando frames desconhecidos
  — inclusive `APIC` com artwork de centenas de KiB — pelo tamanho declarado,
  sem carregar o payload. A única alocação é uma janela fixa no heap
  (`std::nothrow`); a posição do descritor não muda e nada de
  `open`/`openat`/`dup`/`close` é chamado. Header inválido, versão fora de 2..4,
  syncsafe com bit `0x80`, tag acima do teto, tag que não cabe no `size`
  recebido, frame de tamanho 0, frame que cruza o fim da tag, área final depois do
  último frame com qualquer byte não-zero (inclusive depois de um zero inicial,
  validado em blocos limitados pela janela e sem alocação extra), short read/erro
  de I/O e falha de
  alocação rejeitam a tag inteira e deixam `out` intocado; só então título,
  artista e álbum não vazios são copiados (frame vazio não sobrescreve). Flags:
  `unsynchronisation` (`0x80`), extended header (`0x40`) e bits reservados do
  header rejeitam; experimental (`0x20`) e footer (`0x10`, só v2.4) são
  tolerados porque não deslocam o payload; em v2.2 qualquer flag de header
  rejeita; frame-alvo com qualquer flag de frame rejeita a tag, enquanto frame
  não-alvo com flags é pulado pelo tamanho. Essa perda de metadado é
  fail-closed intencional e não altera o playback. A task do scan não declara
  `track` para decodificar metadados: `read_metadata` usa só o struct leve e os
  donos (scan e player) copiam `title`/`artist`/`album` não vazios para o `track`. O app
  `cyberdeck.music` em `cyberdeck_music_app.{h,cpp}` registra o
  comando de terminal `music` como app foreground único, sujeito ao lifecycle e
  exclusividade do runtime; `queue /diretorio` inicia scan assíncrono,
  `list`, `select <n>`, `play [n]`, `pause`, `resume`, `stop`, `next`, `prev`, `seek
  <segundos>`, `volume`, `shuffle`, `repeat`, `status` e `help`. O scan limita a
 64 MP3 regulares e consulta o secure-open do shell; mantém READ lease durante
  enumeração e só publica uma fila completa após validar grant/lifecycle. Para
  cada arquivo admitido, o descritor já aberto é usado para ler a ID3 antes do
  `close`, então `track.title` recebe o título real, `track.artist`/`track.album`
  os campos presentes, e o título cai no nome do arquivo
  (com extensão) quando a tag falta ou não traz `TIT2`; o fallback é
  `sanitize_display_text(next_name, ...)`, que mantém o nome legível sem byte
  inválido. O playback worker usa o mesmo sanitizador para o basename fallback
  antes de publicar `snapshot.current` (por atribuição integral, sob geração),
  mantendo NOW PLAYING/status em UTF-8 válido e expondo o flag
  `track.title_from_filename` (verdadeiro só quando não houve `TIT2`); o caminho
  de erro fixa a identidade do request que falhou em vez de manter a faixa
  anterior. `test_music_player.cpp` cobre basename inválido, acento válido, truncamento
  atômico, tripla completa, troca sem herança, erro e leitura de álbum pelo fd. O `track candidate` do walker também é uma única
  alocação reutilizada no heap, criada uma vez antes do lambda recursivo e
  liberada por RAII; falta de memória aborta o scan antes de enumerar. Assim,
  nem a decodificação nem o caminho por arquivo adicionam um `track` inteiro à
  stack de `music_scan`. `test_music_scan_stack_contract.py` fixa essas condições.
  `scan_entry`
  registra `uxTaskGetStackHighWaterMark(nullptr)` como bytes livres antes do
  `vTaskDelete`, com a stack de 6144 bytes fixada por
  `test_music_scan_stack_contract.py` (que também falha se `read_metadata`
  voltar a declarar `track` na stack). Uma
  trava curta serializa a publicação final com stop/poweroff: quiesce fecha a
  admissão do scanner e marca cancelamento antes de aguardar o worker; uma
   operação de secure-open já em voo não pode publicar resultado stale após esse
   fence. Novos scans também são recusados quando o coordinator SD não está OPEN.
    A enumeração e os waits continuam fora da UI. REQ-PLAYER-01 acrescenta scan
     recursivo lexicográfico de `/musica` (root=0, profundidade máxima 8), secure
     opendir/open e máximo 64 com status truncado. Para manter memória de enumeração
     bounded independentemente da quantidade de entradas de um diretório, o scan usa
     `include/apps/music/cyberdeck_music_scan_batch.h::scan_name_page` (64 nomes de até
     128 bytes, heap, uma alocação por scan): cada passagem guarda os menores nomes do
     diretório e só repete a leitura com o último nome processado como marca d'água
     quando a página transbordou. Cada diretório é aberto uma vez por página em vez de
     uma vez por filho (antes o seletor relia o diretório inteiro para cada nome),
     mantendo a mesma ordem lexicográfica e o mesmo conjunto truncado. Descer em um
     subdiretório invalida a página compartilhada e o pai a recarrega a partir da
     própria marca d'água. Cada
     `readdir` distingue EOF de erro via errno e qualquer erro/close failure aborta
     antes da publicação. Fila e seleção antigas são limpas
     ao admitir o scan. Pelo REQ-PLAYER-01 aprovado, `music` sem argumentos
      abre/foca a interface dedicada e inicia nova busca `/musica`; os subcomandos,
      incluindo `status` e `queue`, exigem o foreground ativo. `player` não cria
      app separado. Manager/view/adapter em
       `cyberdeck_music_manager.{h,cpp}` e `cyberdeck_music_view.{h,cpp}` isolam
        input/render. A view ocupa o display, reajusta layout em `LV_EVENT_SIZE_CHANGED`,
         mostra status/progresso, controles e lista rolável bounded a 64 itens; ↑/↓
         movem seleção/highlight e fazem `lv_obj_scroll_to_view` sem playback,
          ←/→ navegam faixas, +/− ajustam volume, P inicia a faixa selecionada e N
          permanece sem binding; status
        ocupa até três linhas; labels de faixa/controle têm dimensões fixas e
        `LV_LABEL_LONG_MODE_DOTS` preserva o texto da origem sem invadir widgets
        vizinhos. Um rodapé fixo `footer_` (label `kMuted` #8A8A8A, criado depois
        de `list_`) ocupa a faixa inferior da surface; `layout()` reserva
        `footer_y = height - pad - footer_height`, com `footer_height` de `line`
        em paisagem e `2 * line + 2` em retrato (a dica plana tem 71 caracteres
        = 767,7 px a 10,8125 px/char, acima dos 680 px de conteúdo do retrato),
        e mede os dois cartões
        por `footer_y` (paisagem `footer_y - pad - y`, retrato
        `(footer_y - y - 2 * pad) / 2`), então nenhum cartão cresce sobre a dica
        de atalhos. O texto é fixo e igual nos modos normal e comando: uma linha
        (`kMusicControlsHint`) em paisagem e a quebra explícita após `seek`
        (`kMusicControlsHintPortrait`) em retrato, sem medir texto em runtime.
        Como `layout()` também roda a cada atualização de status (~4x/s), o
        setter é gated por `footer_landscape_` (`std::int8_t`, `-1` = nunca
        aplicado, resetado em `destroy()`): reaplicar a mesma string faria o
        LVGL liberar/re-alocar o texto e invalidar a faixa de 1232x22 px a cada
        tick. `test_music_player_ui_contract.py::footer_issues` exige o sentinela
        no header, o `lv_label_set_text(footer_, ...)` como corpo do `if` da
        orientação e o reset em `destroy()`, com provas de mutação para a guarda
        removida e para o sentinela não resetado. O cartão NOW PLAYING também tem
        uma região própria de identidade da faixa em execução (`meta_title_`,
        `meta_artist_`, `meta_album_`, seam `now_playing_text{title,artist,album,
        title_from_filename}`): os labels são criados depois de `controls_`, então os
        índices históricos de `now_playing_->children` não mudam, ocupam uma linha
        cada com `LV_LABEL_LONG_MODE_DOTS` e largura interna. `render_now_playing(
        const cyberdeck_music::track&)` pinta o texto verbatim e usa o placeholder
        único `kUnavailableText` para campo vazio; `render()` (status) e
        `render_browser()` nunca escrevem a região. Quem a alimenta é
        `cyberdeck_ui.cpp::process_music_status` com `playback.current`, atrás de
        `if (has_playback_snapshot)`; `destroy()` zera labels e textos.
        `test_display_views` cobre tripla, independência do browser, placeholders,
        flag de fallback, layout portrait/landscape/Command e lifecycle, e
        `test_music_metadata_contract.py` fixa o wiring, a cobertura de glifo do
        placeholder e o limite derivado `k_max_album_bytes + literal ≤
        ui_dump::k_max_text_bytes`. O scroll permanece exclusivo da lista; Command
       usa textarea na mesma surface e o roteador da UI encaminha exclusivamente ao
       parser do app, consumindo texto fora do overlay para preservar a linha shell.
       Seleção altera índice sem iniciar reprodução; stop por Esc ou
       troca cancela/junta scan e para playback; `application::stop()` registra
       estágios cancel_scan, scan_join_complete, player_stop e falhas sem expor
       caminhos; falha mantém foreground/grant/quota
      ativos e bloqueia a troca, permitindo retry. `tests/host/keymap/player_traceability.md`
     define os cenários de aceite foreground, falha, limites, segurança e regressão.
      Como o tema default do LVGL está em modo light, a view sobrepõe o estilo que
      ele aplica: a barra de progresso é `lv_slider` de propósito (mantém o seek por
      toque/arraste em `progress_released` -> `seek_ratio`), mas MAIN fica `kBorder`
      (cinza de borda, para a trilha permanecer visível do início ao fim em vez de
      sumir no `kSurface` do cartão) com `bg_opa` `LV_OPA_COVER` explícito — o tema
      aplica `LV_OPA_20` no MAIN via `bg_color_primary_muted`, então só a cor deixaria
      a trilha a 20% sobre o cartão (medido #080A08 no aparelho) — sem raio/borda,
      INDICATOR usa `kWhite` (o tema
      pintaria com o primário azul) e
      o KNOB fica invisível (`bg_opa` transparente + `pad_all`/`radius`/`border_width`/
      `shadow_width` zerados), porque `draw_knob` sempre desenha um retângulo nessa
      parte. Os nove botões de controle usam `kSelected` (#303030, o mesmo cinza
      elevado da linha selecionada da biblioteca) sem borda, raio ou sombra, no
      mesmo padrão das linhas da biblioteca — `kBlack` continua sendo apenas o
      fundo da surface da view, porque é mais escuro que o cartão; `test_display_views` verifica os valores
      finais pelo shim (que ignora o seletor de parte, logo o `bg_opa` do slot é o da
      última escrita, KNOB) e
      `test_music_player_ui_contract.py::progress_style_issues` fixa o track
      `LV_PART_MAIN` em `kBorder` com `bg_opa` `LV_OPA_COVER`, o
      `LV_PART_INDICATOR`/`LV_PART_KNOB`, exige que cada slot fixado continue
      sendo a última escrita da parte (uma escrita posterior vence no LVGL e o
      tema volta a aparecer, sem que o shim perceba) e rejeita mutações
      (AC-MUSIC-13). Os filhos dos cartões (`now_playing_`, `list_`) derivam a
      largura de `lv_obj_get_content_width(...) - 2 * kCardInset`, com
      `kCardInset = 8` documentando o `pad_all` de `card()`: o filho fica a
      `border + pad + inset` da borda esquerda, então a borda direita mantém o
      mesmo inset (simétrico) para barra de progresso, coluna direita dos
      controles e linhas da lista. Antes, `now_width - 16`/`browser_width - 16`
      media o cartão externo (ignorando borda/pad) e deixava esses filhos 1 px
      além da borda do cartão (medido no aparelho: barra 574 vs cartão 573).
      `test_music_player_ui_contract.py::card_inset_issues` fixa essa derivação e
      rejeita as mutações de volta para `now_width - 16`/`browser_width - 16`, o
      inset subtraído uma única vez e o nome/valor de `kCardInset` fora do
      `pad_all` de `card()`.
   - `cyberdeck_music_player.{h,cpp}` é o serviço FreeRTOS de playback em
    background: fila bounded de requisições (`xQueueCreateWithCaps`) e worker
    criado por `xTaskCreateWithCaps` com `k_worker_stack` de 8192 bytes e
    `MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT`; TCB e pilha pertencem ao kernel e o
    player não guarda buffers próprios de task. Mantém READ lease longa até fechar o FD,
  stream de blocos bounded, decode minimp3, estados/progresso, pausa/seek e
  geração monotônica por comando para descartar plays obsoletos e impedir que
  um dequeue posterior limpe cancelamento de stop/halt;
    quiesce/join antes do drain SD. Repetição/auto-avanço por EOF continua no
    mesmo ciclo do worker, reutiliza o request atual e mantém exatamente uma READ
    lease; não re-enfileira requests que deixem leases presas. A app depende de `player_interface` injetável;
   o player implementa essa porta sem alterar o comportamento do singleton. O
   comando `prev` sincroniza seleção e posição atuais do player antes de aplicar
   a regra de reiniciar a faixa após 3 s; EOF atualiza seleção publicada junto
   ao índice interno antes de enfileirar a próxima faixa, sob o mesmo lock e
   guard de geração.
    worker publica completion (`worker_exited` + give do semáforo `finished`) como
    último acesso aos handles e então parkeia em `vTaskSuspend(nullptr)`, seguido de
    um laço `vTaskDelay(portMAX_DELAY)` inalcançável como fail-safe: retornar da entry
    dispara `panic_abort` porque o build usa `CONFIG_FREERTOS_TASK_FUNCTION_WRAPPER`.
    `stop()` é o dono único do teardown: aguarda completion com timeout (timeout
    retorna false sem liberar nada, preservando fila/semáforo/task/initialized, e a
    repetição é idempotente porque a task já sinalizou e está parkeada), chama
    `vTaskDeleteWithCaps`, zera `task` e só então libera fila (`vQueueDeleteWithCaps`)
    e semáforo. Falha de `start()` na criação do worker loga `stage=worker_task` e
    libera fila/semáforo; `stop` descarta requests pendentes, enfileira wake sentinel
    e aguarda completion mesmo quando a fila estava cheia.
    `test_music_player_teardown_contract.py` fixa esse contrato (criação com caps,
    exatamente um `vTaskDeleteWithCaps(impl_->task)`, nenhum `vTaskDelete(`, park
    depois do give, `k_worker_stack == 8192` e ordem de liberação).
    `start()` também reinicia o snapshot sob `state_mutex` (ordem
    `lifecycle_mutex` → `state_mutex`, como em `stop()`): `state`, `current`,
    `position_ms`, `duration_ms` e `failure_stage` voltam ao default de
    `snapshot{}`, enquanto `impl_->volume` (campo separado) persiste. Sem esse
    reset a sessão reaberta herdava `playing`/faixa/posição da sessão anterior e a
    UI mostrava reprodução sem áudio (fw `33e9f0aa`). `status()` continua copiando
    `impl_->state` sem fallback por `initialized`.
   metadados continuam sendo puladas sem alocar seu conteúdo integral; tamanhos
   syncsafe são validados contra o tamanho do arquivo. A extração de metadados
   fica em `cyberdeck_music_metadata.{h,cpp}` e é chamada tanto pelo player ao
   abrir a faixa quanto pelo scan antes do `close` do descritor. O snapshot registra
   estágio de falha bounded (`open`, `id3`, `decode`, `codec_start`,
   `codec_write`, `read`, `io`); `music status` mostra `error_stage` apenas em
    estado error. Publicação é protegida pelo mutex e geração do playback. Logs
    operacionais marcam worker/file-open, início e fim do codec, primeira escrita
    PCM e falha final (stage/generation), sem registrar o caminho do arquivo nem
     emitir log por frame. Após um `music play 1` manual sem serial aberta
   travar/reiniciar o Tab5, `-fstack-usage` do compilador ESP32-P4 mediu 17.200 B
   no `mp3dec_decode_frame` original versus stack de 8.192 B da task. Correção
   candidata: scratch no heap uma vez por faixa, com erro `decode` se indisponível;
   `mp3dec_decode_frame_with_scratch` local mede 976 B, worker 1.152 B. O wrapper
    upstream permanece disponível; adaptação em `components/cyberdeck/THIRD_PARTY.md`.
   - `cyberdeck_music_duration.{h,cpp}` (`include/apps/music/` e `src/apps/music/`)
     é o probe puro (apenas `std`, sem ESP-IDF/LVGL) que resolve a duração da
     faixa uma única vez por sessão. `mp3_probe` carrega `duration_ms` (0 =
     desconhecida, fail-closed), `has_toc` e `toc[100]`.
     `mp3_probe_bytes(data, size, audio_bytes)` valida o header MPEG no offset 0
     (sync 11 bits, Layer III, versão válida, bitrate 1..14, sample rate 0..2 e
     frame coerente), procura `Xing`/`Info` em `4 + side_info` (flags BE:
     `0x1` frames → `frames * spf * 1000 / hz`; `0x2` tamanho em bytes ignorado;
     `0x4` copia os 100 bytes de TOC) e, sem Xing, estima pela média dos frames
     completos presentes no buffer (cap 48) extrapolada para `audio_bytes`;
     frames 0/`>0xFFFFFF` e duração > 24 h falham fechado.
     `mp3_audio_offset(fd, file_size, offset)` valida/salta o ID3v2 via `pread`
     sem mover o descritor. `mp3_probe_fd(fd, file_size, offset)` é o probe de
     arquivo inteiro usado pelo player: `pread` de 4 KiB no heap, `Xing`/`Info`
     tem prioridade absoluta e, sem o tag, a média vem de amostragem
     distribuída. `mp3_window { bytes, samples }` e
     `mp3_frame_window(data, size, out)` medem uma janela: ressincronizam no
     primeiro header confirmado pelo header seguinte (um `0xFF` isolado não
     vale), percorrem só frames completos com `hz`/`spf` iguais aos do primeiro
     e somam bytes e amostras; janela sem esse par de headers falha fechado e
     zera `out`. `mp3_probe_fd` lê `k_window_count = 32` janelas de
     `k_window_bytes = 2048` em `offset + audio_bytes*i/32` (69632 B de I/O por
     abertura, teto de 72 KiB), reusa **um** buffer de 2048 B no heap (nunca na
     stack: o worker tem 8192 B) e extrapola
     `duration_ms = samples*1000*audio_bytes/(hz*bytes)`; nenhuma janela válida
     ou header inválido no offset 0 → `duration_ms = 0` (fallback do player).
     `audio_bytes = file_size - offset`, então tags de cauda contam como áudio.
     O player chama `mp3_probe_fd` uma vez, logo após o skip de ID3, retém o
     `mp3_probe` inteiro como constante da sessão (duração + TOC), grava
     `state.current.duration_ms` e só usa o fallback do primeiro frame
     decodificado (`decoded_frames == 0`) quando o probe falha; as publicações
     por frame repetem a mesma constante. `elapsed` acumula amostras
     (`played_samples` + `played_base_ms`) em vez de truncar ms por frame.
     `mp3_seek_target(probe, offset, audio_bytes, target_ms)` resolve o início
     do seek: com TOC, `percent = min(99, target_ms*100/duration_ms)`,
     `byte = offset + toc[percent]*audio_bytes/256` (clamp em
     `offset..offset+audio_bytes`) e `position_ms = percent*duration_ms/100`;
     sem TOC mantém o mapeamento linear (`position_ms = target_ms`), exato em
     CBR, e também limita `byte` a `offset+audio_bytes` (alvo acima de
     `duration_ms` não escapa do payload); duração 0 falha fechado em
     `offset`/0. O laço faz `lseek` no `byte`,
     reinicia `played_base_ms = point.position_ms` e `played_samples`, e descarta
     os frames decodificados (sem `cyberdeck_audio_output::write` nem publicação
     de posição) até cobrir `target_ms - point.position_ms`, limitado a 5000 ms;
     ao terminar, `played_base_ms = target_ms` e a escrita volta. Cada seek emite
     uma linha `playback seek` com alvo, byte, posição do TOC e ms descartados. O
     laço também tolera frame vazio (`samples == 0 && info.frame_bytes > 0`): o
     frame já foi consumido pelo `memmove`, então apenas `continue`, contando
     consecutivos e zerando no sucesso; acima de 64 consecutivos volta a falhar
     `decode`. `samples < 0`, `hz` fora de 8000..48000, `channels` inválido,
     `frame_bytes <= 0`, EOF e `decoded_frames == 0` continuam fatais. Testes:
     `test_music_duration` (alvo incremental com objetos/depfiles,
     TEST-MUSIC-DUR-01..04, os casos de `mp3_seek_target` em
     TEST-MUSIC-DUR-08, `test_frame_window` e `test_distributed_vbr_sampling`
     em TEST-MUSIC-DUR-14), `test_music_player_duration_contract.py`
     (TEST-MUSIC-DUR-06/09 estrutural, `.PHONY` no agregado `test`, sem entrada
     em `BINS`) e `test_music_player` cobre TEST-MUSIC-DUR-05 (fixture VBR),
     TEST-MUSIC-DUR-07 (fixture real `fixtures/music/vbr-1s.mp3`, 5196 B, seek
     de 400 ms sem `error_stage=decode`) e TEST-MUSIC-DUR-13 (mesmo fixture com
     `toc[50] = 150` → byte 3062, sequência de frames `samples == 0` conferida
     em runtime com o decoder de produção, seek a 50% da duração).
     Falhas do lifecycle inicial agora registram estágio específico (`storage_grant`,
     `player`, queue, completion semaphore, worker task ou scan completion semaphore)
     sem SSID/caminhos; `app info` continua expondo o resultado genérico do supervisor.
      O payload da fila bounded do player é alocado com `xQueueCreateWithCaps` em
      PSRAM byte-addressable (`MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT`), mantendo o
       control block FreeRTOS em memória interna; rollback/stop usam
       `vQueueDeleteWithCaps`. O worker usa stack em PSRAM e TCB estático em alocação
       interna dedicada (rollback se faltar RAM); `test_music_player` cobre as
       capabilities e rollback de queue, completion semaphore, TCB e worker task,
       além do lifecycle no host.
    liberação após completion. Boot normal de 2026-10-27 confirmou LVGL/touch usando
   buffers DMA PSRAM após Hosted/Wi-Fi. O mesmo boot revelou assert posterior em
   `xTaskCreateStaticPinnedToCore` (`portVALID_TCB_MEM`) porque o `StaticTask_t`
   estava dentro do `impl` alocado na PSRAM; agora o TCB é alocação interna dedicada,
   coberta por `test_music_player` e pelo contrato de integração. Essa variante já
   foi buildada, mas ainda não foi flashada/validada fisicamente. Validação física do
   build `3c21fe901d934f36583efb02959f8540c55c9fb0302a3c5016895b61341d00cd`
      não alcançou o firmware: após flash verificado, o ESP32-P4 panicou no boot em
      `PC=0x4fc0424c`, `MTVAL=0x50091000`, antes de qualquer log Hosted/app; causa
      ainda não simbolizada. O sistema não deve declarar esta variante validada.
      A validação física anterior identificou
     `xQueueCreate` falhando com depth 8/item 268 B junto de falha na task BLE e
     socket HTTP; o motivo do esgotamento de memória interna permanece sistêmico e
     não é resolvido integralmente por esta realocação.
    `test_music_decoder_stack_contract.py` verifica ownership/stack;
   `test_music_decoder_scratch.cpp` compara duas frames decodificadas com o
   wrapper upstream e scratch externo (PCM/status iguais, ASan/UBSan limpos).
   `test_music_scan_stack_contract.py` (alvo `.PHONY` no agregado) fixa que
   `read_metadata` usa `metadata&` sem `track` na stack, que o fallback do scan
   chama `sanitize_display_text`, que a stack de `music_scan` continua em 6144
   bytes e que `scan_entry` publica o high-water mark antes de se autoexcluir.
     `test_music_decoder_scratch_bin` é binário listado em `BINS`; `test_music_decoder_stack_contract.py` e
     `test_music_scan_stack_contract.py` são contratos Python executados no agregado `test`, sem entrada em `BINS`. O alvo
    `test_music_manager_bin` e `test_music_command_controller_bin` são testes
    monolíticos fora dos 27 candidatos per-TU da fixture incremental; o mesmo
    vale para `test_lvgl_dispatch_state_bin`, apensado ao final de `BINS +=`
    para preservar o formato `BINS := test_shell_help_bin ...` exigido pelos
    contratos de shell-help e BLE-background. Assim o
    contrato preserva a fixture de 27 IDs/176 TUs e verifica 83 bins únicos no
    total. Host/build passaram; firmware corrigido SHA-256
    `0bcb094320d7563f2d6b8d590a5220f417ba1b25f7ac3ff76550107b324c116d`
    gravado e verificado em `/dev/ttyACM0`. Boot com checkpoint, uptime 48→53 s,
    safe_mode=false, interrupted_boots=0, Wi-Fi com IP e sem erros RPC/RX/panic
    na captura `/tmp/opencode/music-scratch-boot.raw`. A abertura serial ainda
    causou reset USB. Teste manual posterior do usuário voltou a travar
    e reiniciar ao tocar: a correção de stack foi insuficiente. Coredump está
    desabilitado (`sdkconfig`); sem log contemporâneo não há backtrace para
    localizar a falha restante. Nenhum novo play/flash após esse relato.
    `cyberdeck_audio_output.{h,cpp}` integra
  `bsp_audio_codec_speaker_init`, codec ES8388, volume limitado a 50 e comuta
  amplificador do speaker conforme detecção do jack; o jack recebe saída do
  codec. A tabela `backend` é seam aditiva e instalável antes da primeira
  inicialização, permitindo exercitar codec/roteamento com callbacks determinísticos.
  A presença de fone para a pausa automática tem porta própria:
  `bsp_headphone_detect_state()` converte o pino do expander em
  `PRESENT/ABSENT/UNKNOWN` (as três chamadas de configuração precisam funcionar
  antes de confiar na leitura) e `bsp_headphone_is_connected()` mantém o contrato
  booleano da rota, com pino ilegível preservando o amplificador.
  Falha ao desligar o amplificador mantém estado de rota em falha, força retry e
  bloqueia start/write até a rota segura ser confirmada.
  `start(rate, channels, volume)` é idempotente porque o player o chama a cada
  frame PCM: com codec já aberto na mesma taxa/canais ele não toca o barramento
  I2C do codec — `set_volume` só é escrito quando `volume != active_volume`
  (guardado no adapter, zerado por `stop()`) e a rota usa o `update_route()`
  throttled de 500 ms; `update_route(true)` (leitura forçada do jack) ficou
  restrito à abertura e o `stop()` mantém a checagem forçada ao desligar o
  amplificador. `set_volume()` público continua aplicando sempre e atualiza
  `active_volume` no sucesso.
  `components/m5stack_tab5/CMakeLists.txt` compila `bsp_audio.c` e declara
  `esp_codec_dev`/expander como dependências. `bsp_audio_init()` configura o
  I2S com `dma_desc_num=8`/`dma_frame_num=512` (~85 ms a 48 kHz, contra os
  ~30 ms do default `6 x 240`) para absorver hiccups de SD/Wi-Fi/redraw; TX e
  RX alocam 16 KB de DMA interno cada (8 descritores de 2048 B por canal, então
  o maior bloco contíguo exigido é 2048 B; `sys.info` reportou `dma_largest`
  43008). Essa era a causa dos cortes audíveis: o usuário confirmou em fw
  `9bfd6410` que eles pararam após a mudança.
- O código upstream minimp3 revision
  `ea99364f61c14656440e8d77e9c233ccf3124633` está em
  `components/cyberdeck/third_party/minimp3/minimp3.h`, com licença CC0 em
  `third_party/minimp3/LICENSE`; `components/cyberdeck/THIRD_PARTY.md` registra
  origem/revisão. `components/cyberdeck/CMakeLists.txt` compila model, app,
  player e adapter de áudio. `cyberdeck_system_apps.cpp` registra o app e seu
  comando.
- `cyberdeck_app_storage.{h,cpp}` expõe API aditiva de abertura read-only
  bounded; `cyberdeck_local_shell.{h,cpp}` resolve caminho virtual e retorna FD
  regular sem symlink/traversal, propriedade transferida ao player, que mantém
  a lease do coordinator até fechar. `cyberdeck_local_shell_opendir` entrega um
  `DIR*` oriundo de walk openat/O_NOFOLLOW em hosts; no ESP-IDF valida namespace,
  confinamento e tipo por `stat`, então enumera diretamente com `opendir` no VFS
  FATFS (que não possui symlinks e não implementa fdopendir nem abertura de
  diretórios via `open(O_DIRECTORY)`). A abertura do arquivo de cada entrada
  continua sendo revalidada pelo secure-open. A enumeração musical é bounded
  por uma matriz de 64 tracks heap-backed e um scanner recursivo de profundidade
  máxima 8; cada diretório escolhe incrementalmente o próximo nome ordenado sem
  acumular entradas. O início da busca limpa a fila; erro real de `readdir` ou
  `closedir` não publica tracks parcialmente descobertas. `test_music_app.cpp`
  injeta falha de `readdir` depois de uma entrada e verifica que a fila fica sem
  tracks parciais; a fixture `tagged.mp3` (ID3v2.3 com `TIT2` UTF-8) prova que
  `track.title` vem da ID3 no primeiro scan e sobrevive ao scan recursivo da raiz,
  enquanto os outros arquivos mantêm o nome com extensão como fallback;
   `test_music_scan_opendir_contract.py` guarda a branch ESP/FATFS e as ligações
   manager/view/input/adapter da UI.
  O manifesto único de `cyberdeck.music` declara `music` como comando principal
  e `player` como alias para a mesma aplicação; o contrato e a fixture de
  `test_shell_help.cpp` acompanham ambos sem duplicar o registro do app.
  Poweroff inclui estágio `music` após
  fechar admissão SD e antes do drain; `cyberdeck_music_poweroff_quiesce` cancela
  e aguarda scan e player.
- Os testes adicionados ao Makefile incluem `test_music_model.cpp` para a lógica
  pura (incluindo a transcodificação UTF-8 de acentos/pontuação de
  `decode_id3v2_text`, a matriz de álbum/fail-closed e, no envelope de 1 MiB,
  `test_id3_large_tag_frame_walk` — v2.2/2.3/2.4 com APIC de 252112 bytes antes e
  depois dos textos, decoy `TIT2` embutido no artwork, tag exatamente no teto com
  textos após artwork quase no teto e teto + 1 rejeitado — e
  `test_id3_frame_bounds_flags_and_all_or_nothing` — tamanho 0, frame cruzando o
  fim, resto curto vs padding, zero seguido de lixo na área final (rejeitado com
  sentinelas), padding zero com vários blocos aceito, matriz de flags de
  header/frame e sentinelas),
  `test_music_metadata_io.cpp` (alvo `.PHONY` `test_music_metadata_io`, `_bin` em
  `BINS` e uma entrada no agregado `test`) para o leitor streaming sobre arquivos
  temporários reais: fixture com a geometria do arquivo relatado (payload 254209,
  `APIC` 252112, padding 1757) e variante APIC-primeiro, posição do fd preservada
  e idempotência, nenhum `open`/`openat`/`dup`/`close` durante a leitura, bound de
  leitura (maior `pread` ≤ `k_id3_read_window_bytes`, total menor que o payload do
  APIC, zero sobreposição com o artwork), `TIT2` de 300 KiB truncado em
  `k_max_title_bytes`, injeção de short read/`0`/`-1` via `--wrap=pread`, arquivo
  truncado com `size` antigo, falha de alocação (`operator new` local) e igualdade
  de alocação entre tag compacta e tag no teto, além de v2.2/v2.4, flags, padding
  final zero aceito (inclusive maior que uma janela, validado em blocos) vs zero
  seguido de lixo rejeitado com `out` preservado, arquivo sem `ID3` e `size` menor
  que a tag,
  `test_music_id3_contract.py` (alvo `.PHONY` `test_music_id3_contract` no agregado
  `test`, com pré-requisitos nos dois headers, nos dois fontes de música, no plano,
  no manual e no Makefile — sem artefato `_bin`) como contrato **estrutural** que
  complementa os testes comportamentais: deriva do header as três constantes
  (teto de 1 MiB contado como header + payload e janela de leitura), exige
  `pread` por offset e a ausência de `open`/`openat`/`dup`/`fopen`/`close`/
  `lseek`/`read` sequencial, uma única alocação `new (std::nothrow)` exatamente
  do tamanho da janela, avanço por `header_bytes + payload_bytes` uma única vez,
  rejeição de cross-end/tamanho 0/syncsafe `0x80`, a política de flags aprovada,
  o wiring do alvo de I/O e do próprio contrato (`BINS`/`.PHONY`/agregado/
  `--wrap`) e a documentação (plano e manual citam 1 MiB e header + payload; o
  plano nomeia a constante; menção remanescente ao envelope antigo precisa de
  marcador histórico na vizinhança, com nomes de fixture isentos),
  `test_music_app.cpp` para comandos/scan com portas injetadas (incluindo o scan
  preenchendo álbum e os negativos de `music status`/`list`),
  `test_music_player.cpp` para fila, cancelamento, leases, lifecycle worker e
  transporte da identidade (`TEST-MUSIC-META-CURRENT-*`, `-READ-FD`),
  shims `music_runtime_shim/freertos/idf_additions.h` e
  `music_runtime_shim/music_freertos_shim.cpp` suportam fault injection de
  semáforo binário e criação de task estática para cobrir rollback de startup.
  O registro de tasks e o log de eventos desse shim vivem em um `shared_state`
  alocado por `shared()` e nunca destruído (as tasks destacadas podem tocar o
  registro durante a saída do processo); `music_test_task_state` continua sendo
  alocado por `spawn_task` e liberado apenas pela própria task; e
   `test_music_audio_output.cpp` para volume, mute, falhas e roteamento via backend
   codec injetável, incluindo o burst de 100 `start()` idênticos (0 escrita de
   volume e 0 leitura de jack), a reaplicação de volume apenas quando muda, a
   troca de jack durante o play aplicada uma vez por janela de 500 ms e a falha
   de amplificador fail-closed no caminho reentrante; o mesmo alvo cobre a rota
   perdida do fone USB (`write_timing::route_lost` sem escrita no codec) contra o
   fallback histórico quando o dispositivo continua presente ou o hook
   `device_present` não é instalado. `test_music_presence.cpp` executa o detector
   puro de presença (janela de confirmação, `unknown` que não pausa, referência
   inicial, as duas fontes na mesma amostra). O timing de escrita usa
   clock host controlável para separar somente route check efetivamente tentado
   e backend write real. Player publica ambas as séries por geração e o serializer
   NDJSON as acrescenta sem remover os campos `write_*` antigos
   (`TEST-AUDIO-WRITE-SUB-01..07`). A geometria do
  DMA de I2S é fixada estruturalmente por
  `test_music_audio_buffer_contract.py` (19 checks, no agregado `test`): valores
  `8`/`512`, `auto_clear = true`, atribuições antes de `i2s_new_channel()`,
  janela derivada de 60..200 ms (o default `6 x 240` calcula 30 ms e é
  rejeitado), limite de descritor, teto de 2304 amostras (`count > 2304`
  retorna false) dentro do ring, com controles negativos para remoção/elevação,
   e fonte única dos valores (TEST-DMA-01..03 são cobertos por esse contrato; sem lógica
   compartilhada adicional, não se duplica teste de fórmula). `MUSIC_METADATA_SRC`/`MUSIC_METADATA_HDR` entram em
  `MUSIC_APP_SOURCES`/`MUSIC_PLAYER_SOURCES` e nas dependências dos dois alvos,
   e sustentam o alvo `test_music_metadata_io` (com `MUSIC_MODEL_SRC`/`_HDR`), que
   linka `--wrap=pread/open/openat/dup/close` para observar bytes, offsets e fd;
   a regra de `$(MUSIC_MODEL_BIN)` passou a declarar `$(MUSIC_METADATA_HDR)` como
   pré-requisito, porque `test_music_model.cpp` inclui o header de metadata: sem
   isso, mudança só no header não recompilava o binário e o alvo reportava verde
   falso (defeito de wiring encontrado na mutação do teto);
  `MUSIC_DURATION_SRC`/`MUSIC_DURATION_HDR` entram em `MUSIC_PLAYER_SOURCES` e
  no alvo incremental `test_music_duration` (`test_music_duration/test.o` +
  `test_music_duration/duration.o`, depfiles em `MAKE_DEPFILES`, `_bin` em
  `BINS`). `test_music_metadata_contract.py` (alvo `.PHONY` no agregado `test`)
  fixa o wiring da região de identidade por `playback.current`, a cobertura de
  glifo do placeholder e o limite `k_max_album_bytes + literal ≤
  ui_dump::k_max_text_bytes`, ambos derivados dos headers. `music_traceability.md` relaciona esses cenários a
  REQ-MUSIC/AC-MUSIC/TEST-AUDIO; os casos de secure-open usam a produção real do
  shell em `test_local_shell.cpp` e exercitam recusa de symlink/traversal sem
  enfraquecer os flags `O_NOFOLLOW`.
 - `cyberdeck_header_view.{h,cpp}` adiciona botão global acionável enquanto há
   playback. O app foreground `cyberdeck.music` possui view dedicada e manager;
   o timer atualiza metadados, estado, progresso e volume da mesma instância.
   Touch oferece previous, play/pause, next, seek ±10 s, volume ±1, Command e
   Play Selected (nove botões); Enter mantém toggle, P inicia do começo a faixa
   destacada e setas navegam. N permanece sem binding. Esc/troca fazem stop/join antes de destruir a
   view; em falha o foreground e seus grants são preservados para retry.
    `test_music_manager` cobre input/close/ownership com callbacks host;
    `test_music_app` retém secure-open durante close para provar cancel/join antes
    do stop, ausência de publicação parcial, preservação do foreground/grant em
    falha e retry. `test_display_views` verifica bounds, truncagem visual e
    geometrias portrait/landscape. REQ-PLAYER-LAYOUT-READABLE e
    REQ-PLAYER-ESC-STABLE, incluindo `AC-ESC-NO-REBOOT`, estão em
    `player_traceability.md`, inclusive REQ-MUSIC-PLAY-SELECTED / TEST-MUSIC-PLAY-SELECTED-01..10; nenhum teste host prova ausência de reboot físico.
   `test_app_runtime` cobre falha de teardown, incluindo estado running preservado
   e revogação de grants somente após stop concluído. A view LVGL real e o áudio
   continuam dependentes de validação manual.
 - `tests/host/keymap/player_traceability.md` rastreia REQ-PLAYER-01 e os cenários
   TEST-PLAYER-* de foreground, scan recursivo/seguro, limite 64, cancelamento,
   controles e regressão. `test_music_app.cpp` cobre app/scan e ordenação; o
   contrato `test_music_scan_opendir_contract.py` verifica a branch ESP/FATFS e
   as ligações atuais manager/view/input/adapter sem se apresentar como prova de
   comportamento LVGL.
 - Validação local do snapshot integrado: agregado host com flags coverage PASS;
  gcovr 87.0% linhas / 94.8% funções / 59.0% branches; scope guard 73 TUs
   cobertas e 15 allowlisted; runtime recovery 23 checks; build ESP-IDF 6.1 PASS.
   A validação mais recente gravou o build com logs diagnósticos: boot/checkpoint,
   `sys.info` e start/status do app passaram, sem WDT/panic; Hosted RPC segue
   falhando (`get_mac`/`set_config` timeout, depois TX SDIO/BLE CP not ready),
   então nenhum scan/play foi enviado nesta sessão. SDIO enumera e negocia RPC V2
   + SW_AGGR; host 3.0.10/CP 3.0.9 é marcado compatível. A/B temporário com
    streaming legado reproduziu a falha, descartando SW_AGGR como causa provável.
    A/B com alocação RX alinhada/PSRAM eliminou `mempool OOM` RX, mas RPC 284
    passou a falhar imediatamente no TX e o BLE continuou CP-not-ready; falta de
     DMA RX é fator, porém insuficiente. Trace posterior comprovou heap DMA interno
     esgotado/fragmentado: TX do RPC 387 falha para 38 B com 703 B livres/bloco
     112; na variante RX-PSRAM, TX do RPC 284 falha para 66 B com 867 B livres/
     bloco 200, antes de esperar resposta. A alocação RX PSRAM remove OOM, mas não
     resolve TX. Heap DMA é causa confirmada da falha TX sob carga; o CP ainda não
      foi validado isoladamente. Fontes Hosted de diagnóstico foram restauradas;
     em seguida, variante CPU-staging foi gravada (SHA-256 do binário
     `e7ee8ddce54e2b27eaa4f711ec0ddc87ea1e68ed6affc515e06fc21e983857d4`). Primeiro
     boot passou checkpoint, conectou Wi-Fi e completou fila de 1 faixa sem
     playback; reabertura serial causou reset USB `CHIP_USB_UART_RESET`. Segundo
     boot ainda não validado além de uptime 5→10 s; Wi-Fi desconectado na janela
     inicial. A variante candidata permanece ativa em dois arquivos ignorados de
     `managed_components` (`eh_host_bus_sdio.c` e `eh_host_mcu_transport_channels.c`);
     sua reprodução explícita está versionada em `tools/esp-hosted-cpu-staging.patch`
      e `tools/prepare_esp_hosted_cpu_staging.py` (aplicar após resolver componentes,
      verificar revisão/hash antes do build; restore reversível). O patch é um
      artefato-fonte necessário ao script; hashes de origem e destino ficam no
      próprio script, sem manifestos auxiliares no componente vendorizado.
      `main/idf_component.yml` fixa `espressif/esp_hosted` em `3.0.10`: o range
      anterior `^3.0.9` resolveu `3.1.0` e impediu o gate de staging. Não
      editar os fontes gerados à mão nem relaxar as verificações por hash.
     `CMakeLists.txt`
     executa verify após project() e antes do link do ELF em cada build:
     reconfigure e build incremental sem patch falham fechado. O teste
     `tests/host/keymap/test_esp_hosted_cpu_staging.py` (alvo focado e agregado)
     verifica round-trip isolado, recusa de drift e gate CMake; suíte host integral
     e reconfigure/build positivos passaram, e reconfigure sem patch falhou como
     esperado. Binário local após reconfigure é `50792ce1e712d1c5cd2336822087b80dc9572f1f176dac986a65da5d8410af34`,
     distinto do binário gravado; não houve novo flash. Não é correção física
     aceita nem aplicada automaticamente. Os marcos de
   codec ainda não foram exercitados no hardware; cobertura host não prova
   I2S/FATFS/codec. Playback, jack e controles permanecem pendentes.
    `tests/manual/music-player-validation.pt-BR.md`
   registra a ordem do gate recovery/Hosted e, para a rodada aprovada de abertura,
   restringe a validação a `music`, `music status`, `music list` e inspeção passiva;
   playback, comandos/teclas/controles que o iniciem e testes speaker/jack ficam
   proibidos sem autorização explícita em outra rodada;
  explicita que `music` sem argumentos é o único ponto de entrada (ativa o app
  foreground, abre a surface e inicia o scan de `/musica`), que `app start`
  isolado não abre a surface, que subcomandos exigem foreground ativo, que o
  console e a ponte Serial-JTAG seguem vivos com o player aberto e a tabela de
  controles (Enter, P, setas com seek de 10 s e volume 0..50, Esc -> shell via
  stop/join);
    `version.txt=1.0.0` identifica o firmware inicial desta linha.

| Arquivo | Simbolos/funcao | Papel |
| --- | --- | --- |
| `tests/host/keymap/test_shell_session.cpp` + `tests/host/keymap/test_shell_help.cpp` + `tests/host/keymap/test_shell_help_contract.py` + `tests/host/keymap/help_traceability.md` + `tests/host/keymap/shim/esp_err.h`, `shim/esp_wifi_types.h`, `shim/freertos/FreeRTOS.h` | `test_shell_help`, `test_shell_help_contract`; REQ-HELP-01..05 | Testa `handle_key`/`execute_line`/insercao de texto com um `host` falso: edicao e historico, comandos locais, portas de tela/Wi-Fi/bateria/log/SSH, tokens de conexao, passe com varios newlines, buffer de passkey e `help` dinamico via runtime real (eco `/$ help`, saida completa exata e ordenacao legacy/app, tags, manifests registrados incluindo lifecycle parado, omissao sem command, deduplicacao, precedencia legacy e ordem deterministica). `test_shell_help.cpp` cobre `<comando> help` para comandos legacy e manifests de app, incluindo desconhecido, sem execução/despacho, preservação da ajuda geral e flags; rastreia `REQ-HELP-DETAILS`. `test_shell_help_contract.py` reconcilia a registry real de 19 apps e manifests reais com fixtures/goldens comportamentais: dez apps com commands, oito serviços sem commands, wiring e uso declarado; é inspeção estrutural, não execução do firmware. `help_traceability.md` mapeia REQ-HELP-01..05 para cenários e evidências. Ambos os alvos estão no agregado `test`; os shims sao minimos e nao espelham logica de producao. |
| `components/cyberdeck/src/platform/display/cyberdeck_ui.cpp` | `cyberdeck_ui_init`, `cyberdeck_ui_deinit`, `cyberdeck_keyboard_input`, `shell_session_host`, `compose_console_line`, `get_rendered_output`, `render_terminal`, `local_key`, callbacks de SSH/Wi-Fi/BLE/cat, `refresh_battery_status` | Fachada LVGL 9: constrói e atualiza widgets, usa as APIs dedicadas `lv_obj_set_hidden`/`lv_obj_set_scroll_chain` para visibilidade e rolagem, mantém o pump de eventos e renderiza, mas não decide o que cada tecla faz. O estado de sessão (linha/cursor, histórico, SSID pendente, chave SSH pendente, buffer de passkey) e o roteamento de teclas/comandos vivem em `cyberdeck_shell_session::session`; a UI implementa a interface `host` (output, BLE, Wi-Fi, SSH, cat, shell local) e traduz `lv_key_t` para `cyberdeck_shell_session::key`. A construção visual do header e do terminal contínuo/teclado fica nos componentes `cyberdeck_header_view` e `cyberdeck_terminal_view`; a fila de entrada física fica no dispatcher `cyberdeck_keyboard_dispatch`; o wrapper físico `cyberdeck_keyboard_input` tem declaração apenas no header privado `platform/input/cyberdeck_keyboard_physical_input.h`, incluído somente por `main/app_main.cpp` (serial/`/control`/HTTP usam `cyberdeck_keyboard_submit_reporting`, origem remota); o pump de eventos BLE (`on_ble_event`/`process_ble_events`/`ble_submit_actions`) permanece na UI e delega o agendamento background ao `cyberdeck_ble_background::scheduler`. O scrollback fica no modelo UTF-8 bounded `cyberdeck_terminal_scrollback::model`; a view envia somente uma janela limitada aos slots de linha reutilizáveis e compõe scrollback, prompt/editor e cursor na mesma superfície. O textarea permanece oculto como alvo do teclado virtual e não duplica estado visual. Saída SSH marca repaint pendente e é coalescida pelo timer LVGL de 100 ms; caminhos interativos continuam com flush imediato. Os eventos SSH usam slots de armazenamento estático fora da stack, contadores de descarte saturantes separados para dados e estados e geração para descartar eventos stale; a geração esperada é invalidada no teardown. Callbacks SSH apenas publicam eventos e não adquirem lock direto do display. Init possui 13 fases de aquisição fail-closed, rollback em falhas parciais e 9 timers LVGL cancelados no teardown antes da árvore; o init é idempotente. O worker de exportação do survey e suas filas bounded de capacidade 1 têm lifecycle app-lifetime e são preservados no teardown/reinit; a task usa stack 8192 e não retém ponteiros de UI/controller. Completion fica na fila até o pump LVGL consumi-la e é aplicada pelo controller somente ao token correspondente; busy mantém nova admissão fechada enquanto a completion não for consumida. Payload/path são limpos após uso ou falha. |
| `components/cyberdeck/include/apps/shell/cyberdeck_shell_session.h`, `components/cyberdeck/src/apps/shell/cyberdeck_shell_session.cpp` | `cyberdeck_shell_session::session`, `cyberdeck_shell_session::host`, `session::execute_line`; REQ-SURVEY-01..02,06,08 / AC-01..02,06,08 | O app de console `cyberdeck.wifi.shell` decide os comandos de survey (a sessão apenas encaminha a linha pelo dispatcher): duração 10–120 s (default 30), início exclusivo, cancelamento, bloqueio de `wifi search` durante amostragem, aviso de impacto potencial na conexão e exportação com confirmação separada para IDs masked (default) ou unmasked. Efeitos passam pelas portas `host` da UI. O controller rejeita solicitação nova enquanto um job está ativo sem substituir a confirmação existente; falhas de job admitido encerram estado somente para o token atual. O catálogo puro `cyberdeck_shell_help.h` formata comandos legacy em ordem com tags `[terminal]`, usage/descrição e parâmetros explicados em linhas próprias; entradas dinâmicas `[app]` seguem ao fim sem duplicar comandos legacy e usam cabeçalho próprio com descrição indentada na linha seguinte. `help` sem argumento mantém esse catálogo; `<comando> help` resolve primeiro o catálogo legacy e depois comandos declarados em manifests registrados, mostrando apenas metadados disponíveis (nome, ID, versão, descrição) sem iniciar app nem despachar comando; não resolvido gera erro explícito. `-h`/`--help` permanecem no dispatch existente. `test_shell_session.cpp` cobre parsing/fluxo shell e permanece no alvo `test_shell_session` e agregado `test`. |
| `components/cyberdeck/src/platform/display/cyberdeck_header_view.cpp`, `components/cyberdeck/include/platform/display/cyberdeck_header_view.h` | `cyberdeck_header_view::view` | Componente visual do header: cria a grade 30/40/30 e os widgets Bluetooth, Wi-Fi e bateria; recebe a versão canônica de `esp_app_desc_t::version`, valida três segmentos decimais sem zero-padding, bounded pelo descriptor e pelo buffer do título e mostra `CYBERDECK5 <version>` com clipping controlado no slot de 30%; aplica exatamente `cyberdeck_font` monoespaciada aos labels de título, relógio, Bluetooth e bateria, mantendo a métrica/line-height compartilhada. A bateria possui três labels — ícone, percentual base e overlay do percentual — e o overlay usa a mesma fonte, é ignorado pelo flex layout e deslocado 1 px para emulação real de negrito; acompanha texto/visibilidade sem alterar fonte, estados, ordem semântica ou geometria; usa `lv_obj_set_hidden` para ocultação e desativa rolagem; recebe somente estado/presentation já resolvidos e não conhece serviços, NVS, I2C ou modelos BLE/Wi-Fi. O botão de música (26x36, transparente, callback `dispatch_music_action`) mantém a centralização e o mesmo `cyberdeck_font`, mas desenha o glifo ASCII `>` porque `LV_SYMBOL_PLAY` (U+F04B) está fora da cobertura e aparecia como caixa; como o tema default é light, ele zera `radius`, `outline_width`, `shadow_width` e `shadow_opa` para não pintar a cápsula cinza em volta do glifo. Rastreia `REQ-HEADER-FONT-01..03`/`AC-HEADER-FONT-01`. |
  | `components/cyberdeck/src/platform/display/cyberdeck_terminal_view.cpp`, `components/cyberdeck/include/platform/display/cyberdeck_terminal_view.h` | `cyberdeck_terminal_view::view`, `cyberdeck_terminal_view::callbacks`, `view::render`, `view::toggle_cursor`, `view::deinit`, `view::begin_touch`, `view::scroll_from_touch`, `view::viewport_capacity` | Componente visual do terminal e teclado virtual: cria uma superfície contínua com labels reutilizáveis, calcula reflow UTF-8 bounded, quebra palavras longas somente em fronteiras de codepoint e mantém cada label dentro da largura disponível, além de manter offset de scroll por linhas com clamp ao viewport. `render(text,cursor_byte)` posiciona um overlay de bloco piscante pelo avanço da fonte `cyberdeck_font`, seguindo as mesmas métricas de reflow e fronteiras UTF-8; sobre glyph inverte as cores e no fim ocupa o espaço seguinte. O cursor só pisca quando sua posição está dentro da janela visível; ao navegar scrollback é ocultado e o repaint preserva seu byte para reposicioná-lo ao voltar ao bottom. `deinit` encerra o timer de blink antes da destruição da view. Gesto vertical de pointer/touch na superfície navega o offset; o estado inicia e permanece ancorado no fim quando já estava no fim, e nova saída afastada preserva a posição até o clamp seguro. O textarea fica oculto e serve apenas como alvo LVGL do teclado virtual; toque no terminal não escreve nem altera o foco de edição. `term.dump` não passa por esta janela visual. `test_display_views.cpp` identifica o overlay por estilo e a linha editável por texto explícito (sem auto-comparação do cursor), cobrindo scroll/blink, fonte `cyberdeck_font`, retorno à posição correta, UTF-8/reflow e remoção do timer; `TEST-CURSOR-05` rastreia `REQ-LAT-04` (`TEST-LAT04-08/09`). `test_lat03_contract.py` e `test_lat04_contract.py` mantêm os contratos estruturais da superfície e do cursor. |
| `components/cyberdeck/src/platform/display/cyberdeck_terminal_scrollback.cpp`, `components/cyberdeck/include/platform/display/cyberdeck_terminal_scrollback.h` | `cyberdeck_terminal_scrollback::model` | Modelo puro de scrollback bounded em 12288 bytes, com poda em fronteira UTF-8. Mantém a saída completa para `term.dump`; a view navega esse snapshot por touch em uma janela de labels reutilizáveis, sem alterar prompt/editor/cursor. |
| `components/cyberdeck/include/platform/display/cyberdeck_ui_post.h`, `components/cyberdeck/src/platform/display/cyberdeck_ui_post.cpp` | `cyberdeck_ui_post::post`, `cyberdeck_ui_post::callback` | Porta estreita de despacho para a task do display: interface sem tipos LVGL (callback + payload opaco) que agenda por `lv_async_call` e so entao acorda a task (`lvgl_port_task_wake`); a recusa reporta falha antes de qualquer wake e nunca assume a posse do payload. E a fronteira que mantem o worker de completacao (camada de app) sem `lv_*`/`esp_lvgl_port` (TEST-WM-05). |
| `tests/host/keymap/test_terminal_scrollback.cpp` + `tests/host/keymap/test_lat03_contract.py` | TEST-LAT03-01..11 | Teste host do modelo real para limites 12287/12288/12289, clear, append fragmentado/corte UTF-8 e viewport 4096 com ASan/UBSan; contrato estrutural fixa textarea somente para prompt/editor, menus/ANSI/SSH, `term.dump`, cursor/senha/Enter e a regressão FIFO/wake. Os harnesses LAT04 de prompt e gap SSH também extraem a UI contra o modelo `cyberdeck_terminal_scrollback::model`, cobrindo append, `text()` completo e `viewport()` sem perda. |
| `tests/host/keymap/test_ssh_output_gap.py` | TEST-SSH-01..05 | Fixture host que extrai a costura SSH da UI e a compila com os TUs reais de filtro/compositor/console/scrollback e todas as dependências SDK do runtime: catálogo, pacote SD, quota, storage e logger. |
| `tests/host/keymap/test_display_views.cpp` + `tests/host/keymap/shim/full/lvgl.h` + `tests/host/keymap/shim/full/esp_app_desc.h` | `test_display_views` | Harness host compartilhado para `cyberdeck_header_view`, `cyberdeck_terminal_view` e `cyberdeck_editor_view`, com shim LVGL completo. O shim de app descriptor fornece versão controlável em teste; o cenário confirma `1.0.0`, aceita `100.0.0`, rejeita formato incompleto e zero-padding, valida o maior título representável e rejeita overflow no slot de 216 px a 720 px com clipping LVGL; o shim espelha o campo version de 32 bytes do ESP-IDF. O TU real do editor é compilado com cobertura e permanece elegível no scope guard; o cenário verifica criação, render bounded/UTF-8, cursor, gesto e teardown. `TEST-CURSOR-01..04` cobre bloco visível/invertido, blink manual/timer e restauração de visibilidade após ocultação por blink, offsets início/meio/fim, UTF-8 com posição após codepoint, newline, wrap de margem e posição inválida/ausente; shim expõe cores e timers determinísticos sem reimplementar o algoritmo de produção. Rastreabilidade de `REQ-HEADER-FONT-01..03`/`AC-HEADER-FONT-01`: verifica `cyberdeck_font` compartilhada e line-height relacional, modo clip do relógio, os três labels da bateria (ícone, percentual base e overlay), overlay de negrito do percentual em 1 px ignorado pelo layout e registro de `outline_width` no shim (sem renderização de outline). Também verifica texto, visibilidade, ordem e geometria exercitados pelo cenário do header, e que o botão de música (26x36, clique preservado) e todas as linhas da biblioteca zeram `radius`, `outline_width`, `shadow_width` e `shadow_opa` no shim. Cobre `REQ-LAYOUT-01/AC-LAYOUT-01/02` com `border_width=0` somente na superfície visível e preservação do cromo do textarea oculto. Simula ponteiro LVGL para `TEST-TERM-SCROLL-01..06`: gesto vertical invertido (baixo -> linhas antigas, cima -> bottom anchor), clamp nos extremos, UTF-8, input prompt/editor oculto e nova saída/resize. |
| `tests/host/keymap/test_lat04_contract.py` | TEST-LAT04-01..09 | Contrato estrutural da superfície contínua: slots fixos bounded, bottom-anchor/overflow via `test_display_views`, textarea oculto, sincronização de cursor/editor, modos de sessão, resize/clear/`term.dump`, ownership de teclado e regressões LAT03. O alvo é executado no agregado `make test` imediatamente após `test_lat03_contract`. |
`TEST-VERSION-01..05` no mesmo `test_display_views` exercita a API real `esp_app_get_description()` via shim: aceita `1.0.0`, `100.0.0` e o máximo visual `1000.0.0`; rejeita `10000.0.0`, formato/zero-padding inválidos e descriptor sem NUL. Mede o avanço dos glifos contra o limite de 216 px derivado de 720 px × 30%; o shim usa avanço 11 px/glyph (176 unidades LVGL de 1/16), enquanto firmware usa as métricas compiladas da fonte física.
O clipping do label continua sendo a proteção gráfica LVGL, não uma política para versões longas: a view rejeita a versão antes de criar widgets quando o texto integral excede o slot mínimo.
| `tests/host/keymap/test_display_views.cpp` | TEST-FOOTER-01..03 | Complementa as relações geométricas do footer musical com oráculo numérico independente: 696x1203 portrait, 1256x643 landscape e retorno a portrait após resize. Dimensões menores que 66 px não são tratadas como suportadas. |
| `components/cyberdeck/src/platform/input/cyberdeck_keyboard_dispatch.cpp`, `components/cyberdeck/include/platform/input/cyberdeck_keyboard_dispatch.h`, `components/cyberdeck/include/platform/input/cyberdeck_keyboard_dispatch_physical.h` | `cyberdeck_keyboard_dispatch::dispatcher`, `event_origin`, `pending_info`, `drain_result`, `submit_physical` | Infraestrutura de entrada: copia snapshots, mantém fila bounded de capacidade 8, serializa enqueue/rollback com mutex, agenda processamento no contexto LVGL e desperta explicitamente a task do port após o agendamento; não interpreta comandos nem conhece sessões da UI. D1 adiciona `submit_result`/`delivery_result`/`submission` (token monotônico não nulo, wrap que nunca reutiliza e falha fechada), `set_remote_admission(hook)` chamado sob o mutex da fila **antes** de alocar/enfileirar e de novo imediatamente antes de invocar o handler (recheck; `denied_fenced` sem handler), `wait_delivered(token, timeout_ms)` sticky e bounded por token sem reenvio, `delivery_of(token)` e dreno que finaliza cada token remoto como `cancelled`; a API legada bool (`submit_reporting`/`wait_delivered`) permanece intacta para serial/HTTP atuais. Nenhum caminho usa LVGL/lock de display. K/D2b-2a: `stop(timeout_ms) -> stop_result{ack,timeout,invalid}` publica `s_admission_closed` (atomico) ANTES de QUALQUER espera de mutex/tempo — submits passam a `unavailable` sem ticket/async e ha recheck sob o mutex contra a corrida; o caminho tipado nao usa `portMAX_DELAY`: um deadline monotonic unico (`xTaskGetTickCount`) limita a aquisicao do mutex e o poll, saldo zero falha fechado, e lock expirado => `timeout` retendo fila/tickets/eventos/mutex + `s_stop_pending` (start negado ate retry ACK); `invalid` (sem sessao e sem stop pendente) nao fecha a admissao, conta o handler em voo em `s_inflight` (incrementado sob o mutex logo apos liberar o ticket e decrementado so no retorno) e espera bounded por in-flight + fila; `ack` drena/finaliza tokens como `cancelled`, apaga a fila e libera o handler UMA vez; `timeout` retem fila/tickets/eventos/mutex e marca `s_stop_pending`, proibindo `start` ate um retry ACK (`invalid` = nada iniciado e nenhum stop pendente). O overload `void stop()` legado (UI ainda nao migrada) usa o budget de 1000 ms e ignora o resultado; o mutex segue vivo entre sessoes para callbacks stale validarem tickets. | A origem é por evento e atribuída pelo dispatcher, nunca por parâmetro: `physical` só existe em `submit_physical` (declarado no header privado, com o wrapper físico `cyberdeck_keyboard_input` como único chamador de produção) e `remote` vem de `submit_reporting`/alias `submit` (serial, /control, HTTP). O consumidor assíncrono repassa `event_origin` para `on_keyboard_event` sem mudar o comportamento normal. `drain_remote_pending()` remove somente eventos remotos, libera os tickets e completa entregas reportadas (acorda `wait_delivered`), preservando eventos físicos enfileirados inclusive Enter/Esc do modal; `pending()` expõe total/physical/remote sem consumir a fila. |
| `components/cyberdeck/include/apps/portal/cyberdeck_portal_click_gate.h`, `components/cyberdeck/src/apps/portal/cyberdeck_portal_click_gate.cpp` | `cyberdeck_display_click::click_at`/`tap_target` + `cyberdeck_portal::click_gate::gate` | D2a/D2b-1: o platform/display (`cyberdeck_serial_click_injector.{h,cpp}`) possui o lock do display e o estado de prova (`s_resume_proof` protegido por `s_resume_mutex`, `s_resume_ready` atomico; ordem display->resume); o stop normal usa `pause_admission()`/`pause_for_serial_stop(remaining)` (pausa reversivel; join fora do lock; cancela sob lock bounded; proof so com registry vazio + `in_flight==0`), `resume_after_serial_start()` consome a prova antes de qualquer falha e so reabre com start `running` + registry/in-flight limpos, e `discard_resume_proof()` invalida em start falho/shutdown; o poweroff usa `close_admission()` + `bridge_quiesce_for_shutdown`/`quiesce_for_shutdown` sticky (retem+quarentena o ambiguo; true so com drain provado) e nunca reabre; `bridge_stop` normal e reversivel e nao publica fence; o lookup do alvo, o job/ticket, o `LV_EVENT_DELETE` e o envio sintetico; o app serial passa SO coordenadas/texto e recebe `scheduled/fenced/backpressure/internal/not_found`, reportando `ok:true` apenas em `scheduled`. Gate puro (D2): tickets monotonos com cap 4, `schedule` nega fenced/backpressure antes do LVGL, `enter` recheca fence/ticket sob o mutex e incrementa in-flight, `exit` decrementa/sinaliza, `arm` publica fenced e espera in-flight==0 sem lock LVGL (timeout sticky); `LV_EVENT_DELETE` invalida o ticket antes de qualquer uso do ponteiro; registry app-lifetime bounded (mesmo cap) + `cleanup_click_job` idempotente (remove o cb só com alvo vivo, cancela o ticket em todo terminal, free 1x) e `quarantine()` sticky quando um alvo é deletado antes do callback consumir (arm futuro falha fechado). Toque fisico no modal nao passa por ele. Testes D2b-1: `test_portal_click_gate` cobre pause/prove_clean/resume, proof default/stale/dirty, epochs stop-before-resume/resume-before-stop e arm/quarantine sticky; `test_portal_input_fence_contract` cobre os 9 RED D2b-1 (assinatura, proof armazenado/consumido/invalidado, resume so no sucesso, start falho descarta, race do proof sob lock), a retry `running`, o precheck paused/no-proof, a geracao de lifecycle do proof/`task_finished`, o start usando `pending_generation()` (prova do stop, getter sob `s_resume_mutex`) e o rollback stopping+handle; `test_serial_lifecycle_contract`/`test_poweroff` cobrem o wiring do stop normal e da API irreversivel de poweroff. |
| `tests/host/keymap/click_injector_harness/{Makefile,test_click_injector_harness.cpp,shim/lvgl.h,shim/bsp/esp-bsp.h,shim/esp_timer.h,shim/freertos/*}` | injector real + shims host | Harness determinístico que compila o TU real `cyberdeck_serial_click_injector.cpp` com `-DESP_PLATFORM` e fake LVGL/FreeRTOS/esp_timer/bsp lock: fila async queued/running, `lv_async_call_cancel` OK/INVALID, delete por widget, lock controlável e sem sleeps. Cobre cap4, fence/pending recusa, delete durante click sem UAF/quarentena falsa, stop normal pause/drain/resume, lock timeout/ambiguo retém, epoch/geração e shutdown sticky; ASan/UBSan (`-fno-sanitize-recover=undefined`). Não prova FreeRTOS/USB/device. |
| `components/cyberdeck/include/apps/portal/cyberdeck_portal_input_fence.h`, `components/cyberdeck/src/apps/portal/cyberdeck_portal_input_fence.cpp`, `components/cyberdeck/include/apps/portal/cyberdeck_portal_input_fence_ui.h` | `cyberdeck_portal::input_fence::policy`, `source`, `decision`, `cyberdeck_ui_portal_input_fence` | Política compartilhada de entrada: após `arm()` nega eventos remotos e aceita físicos apenas durante confirmação; timeout mantém o bloqueio. `resume_after_restore(restored)` depende de ACK externo e não prova restauração sozinho. UI e control server compartilham a instância; `reserve_remote(commit)` lineariza a admissão da fila com `arm()`. A entrada interna da UI arma o fence de teclado, pausa cliques sintéticos, drena remotos e exige `pause_for_serial_stop` (prova reversível de jobs/callbacks sob budget) antes de reportar sucesso. Falha mantém entrada/cliques fechados; o stop serial posterior deve juntar sua task e renovar o proof antes do futuro start. `k_arm_allowed=false` ainda impede chamadas em produção: a tela física Fechar e o lifecycle de restauração não estão ligados. `test_portal_input_fence_contract.py` fixa ordem/recusa e o click injector tem harness próprio. |
| `tests/host/keymap/test_keyboard_dispatch.cpp` + `tests/host/keymap/shim/full/` + `tests/host/keymap/shim/dispatch_real/freertos/` | `test_keyboard_dispatch` | O alvo inclui `shim/dispatch_real` ANTES de `shim/full` (mutex/timed_mutex, semáforo binário com condvar, fila thread-safe e tick atômico) para não mascarar concorrência; os demais alvos seguem no shim no-op. Exercita o dispatcher host com shims de LVGL/FreeRTOS: callbacks ficam agendados ate o pump, wake explicito e FIFO sao observados, a capacidade 8 descarta o nono evento sem duplicacao, rollback de falha do `lv_async_call` preserva sobreviventes e `stop` libera pendentes sem double-free (ASan/UBSan). Origem por evento (physical via header privado, remote via `submit_reporting`/alias) é propagada até o callback, e o dreno seletivo descarta somente remotos completando tickets reportados e preservando o Enter/Esc físico (NEG-INPUT-FENCE-01/02/04); D1 exercita hook de admissão injetado (negação antes da fila e recheck in-flight), tokens por evento (dreno/entrega/timeout/isolamento), token 0/wrap/esgotamento e preserva FIFO físico; `test_keyboard_input_contract.py` valida o single caller físico, os wrappers remotos e a ausência de origem como parâmetro público. Com o fake real, cobre `delivery_of==busy`/wait bounded com hook segurando o mutex, deny×submit sob o mutex, drain seguido de async stale (permanece `cancelled`) e handler in-flight fora do lock (pending→delivered, sem deadlock). K: stop tipado `ack/timeout/invalid`; admissao fechada ANTES da espera e recheck do submit sob o mutex; `stop` usa somente aquisicao timed com o saldo do deadline (sem portMAX no typed), zero budget falha fechado, tick `now-started` unsigned; `s_inflight` incrementado antes de liberar o ticket e decrementado em todos os caminhos; timeout retem fila/tickets/eventos/mutex e `start` falha ate retry ACK; stale async apos ACK nao dereferencia evento/fila; testes K de fila fisica/remota, callback stale, mutex retido, `stop(0)` e retry ACK passam; TSan do alvo 0. UI ainda usa `void stop()` legado sem propagar timeout; migracao/display lock/ESP/device pendentes (K UI/ESP), sem aprovacao. |
| `components/cyberdeck/include/platform/display/cyberdeck_ui.h` | API publica da UI, `cyberdeck_ui_term_dump` | Contrato usado por `app_main`, pelo driver de teclado e pela ponte Serial-JTAG; o dump textual encapsula o lock de display bounded sem expor LVGL. |
| `components/cyberdeck/include/apps/wifi/cyberdeck_wifi_survey_export_controller.h`, `src/apps/wifi/cyberdeck_wifi_survey_export_controller.cpp` | `cyberdeck_wifi_survey_export::controller`, `port`; REQ-SURVEY-06/07, AC-SURVEY-06/07 | Controller de produção é fonte das transições de confirmação, admissão, token/job, start único e completion/publication; a porta estreita admite e libera o gate após aceitação. Falhas de admissão preservam confirmação; expiry a consome. O worker e fila FreeRTOS reais são adapter em `cyberdeck_ui.cpp`; persistência permanece no backend existente. |
| `components/cyberdeck/src/platform/display/cyberdeck_ui.cpp` | `shell_session_host::wifi_survey_export`, `survey_export_queue_port`, `wifi_survey_export_worker`, `process_wifi_survey` | UI delega confirmação/admission/job ownership/start/completion ao controller; adapter só enfileira job real no worker persistente bounded cap 1 e dá start gate após controller aceitar. Worker de app-lifetime não acessa controller nem UI, executa persistência com stack 8192 e publica completion bounded até o pump após reinit; token protege a aplicação do resultado. Filas/worker são explicitamente preservados no teardown; busy mantém admissão fechada até completion ser consumida. Payload/path do port, job e resultado são zerados após uso ou falha. Criação da task sem memória rejeita export sem usar stack menor. I/O fica no worker e backend. |
| `components/cyberdeck/src/platform/display/cyberdeck_font.c` | Fonte monoespaciada | Recurso visual do terminal/header, incluindo os simbolos LVGL de Wi-Fi, menos, carga e Bluetooth; o include LVGL permanece condicionado por `LV_LVGL_H_INCLUDE_SIMPLE` e usa `"lvgl.h"` em ambos os ramos. Os unicos codepoints FontAwesome disponiveis sao `0xF067` (mais), `0xF068` (menos), `0xF0E7` (carga), `0xF1EB` (Wi-Fi), `0xF293` (Bluetooth) e `0xF240..0xF244` (bateria), portanto nao ha glyph de tomada/USB/energia para o caso de alimentacao externa sem bateria. |
| `components/cyberdeck/src/platform/display/cyberdeck_clock.cpp` | `cyberdeck_clock_from_utc`, `cyberdeck_format_clock` | Conversao/formato do relogio GMT-3. |
| `components/cyberdeck/include/apps/system/cyberdeck_time_sync.h`, `components/cyberdeck/src/apps/system/cyberdeck_time_sync.cpp` + `tests/host/keymap/test_time_sync.cpp`, `test_time_sync_contract.py`, `time_sync_traceability.md`, `time_sync_shim/freertos/task.h` | `TEST-TIME-01..17`, `TEST-TIME-STACK-01`, `TEST-TIMELOG-01..08` | Harness host determinístico com seams fake de HTTP/TLS/clock/Wi‑Fi/FreeRTOS e logger/runtime: TimeAPI válida sem fallback, fallback WorldTimeAPI válido, falha dupla, rejeição de schemas/timezone/data/payload oversized sem mutação parcial, teardown entre primária/fallback com novo start e concorrência idempotente; o shim observa `vTaskDeleteWithCaps(NULL)` e os cenários 07/08/17 garantem um teardown por worker, sem vazamento lógico ou double teardown. A cobertura de logging fixa fila durable bounded, máximo de três tentativas por token, ausência de falso sucesso em write/fsync, retenção do evento quando a projection está cheia e logger runtime ausente sem impedir o adaptador aprovado. O contrato de stack exige 16384 bytes e rejeita o legado 6144. Contrato verifica wiring, ambos endpoints e orçamento de lifecycle documentado de 9000 ms. Não acessa rede pública. TEST-TIME-10 permanece manual. |
| `tests/host/keymap/test_time_sync_stop_ack_contract.py` + `cyberdeck_time_sync_stop/start` | W-retry dependency: time_sync owner ACK com maquina de fases | Fases atomicas `stopped/starting/running/stopping` + `generation` sob mutex app-lifetime e `start_done` binario (ACK bounded do start): o start drena o token residual antes de entrar em nova fase, provisiona semaforos/task/callback FORA do mutex, faz rollback LOCAL (remove Wi-Fi bounded ANTES de mutar o contexto, wake/join bounded) quando task-create/add-callback falham e so publica `running`+`request_for_status` (ultimo uso de `ctx.wake`) e entao o ACK, tudo sob mutex curto; um start que perde a corrida para o stop nao libera nada. O stop publica `stopping` sob o mutex, reivindica o dono exclusivo de cleanup (`cleanup_owner` CAS) e remove/join bounded; falha de remocao/join libera o dono e retem callback/contexto/task/wake/`started`, e um `phase=stopping` sem dono aceita retry bounded (sem segundo stop). Contrato cobre ACK antes de mutar, deadline unico/saldo, retencao em timeout, release 1x apos join, rollback local do start, drain, ordem request->ACK e dono exclusivo. O host `test_time_sync` compila o TU real + shim: default, `--remove-timeout`, `--add-failure` e `--join-timeout` PASS (ASan/UBSan e leak detection); o coder tornou `ESP_ERR_NOT_FOUND` idempotente via `remove_acked` no rollback/stop. `--lazy` PASS com a lazy init once/CAS-bounded: 1 `ctx.mutex`, 3 binarios (1 `start_done` + 1 `wake` + 1 `quiesced`), 1 task, 1 callback, sem leak; TSan `--lazy` limpo (sem race de producao; contadores do fake atomicos e `Sem` com guarda de lifetime test-only). O gating do teste e antes do start + fake create barrier limitado a 100 ms; o mutante de double-create antigo (2 mutexes, >=4 binarios) falha sem deadlock. R1 de harness verde; W manager/R2-R4 e device continuam fora. | REQ-PORTAL-09 / AC-09 (W-retry dependency; nao e W integrado) |
| `components/cyberdeck/include/apps/wifi/cyberdeck_wifi_stop_lifecycle.h`, `components/cyberdeck/src/apps/wifi/cyberdeck_wifi_stop_lifecycle.cpp`, `tests/host/keymap/test_wifi_stop_lifecycle.cpp` | seam puro do ciclo de vida Wi-Fi (`lifecycle`, `begin_stop`, `on_join`, `on_quiesce`, `finish_stop`, `begin_start`, `on_resume`, `on_rollback_join`, `on_scan_lock`, `remaining_ms`) | C++17 sem ESP/FreeRTOS e sem mutex proprio; o contexto do manager e o unico dono da instancia e delega as decisoes, enquanto joins/queue/radio permanecem no `wifi_mgr`. Estados `stopped/starting/running/stopping/quarantined` + pending `worker_join_pending`/`listener_quiesce_pending`; deadline unico (teto 600000 ms) que nunca renova no progresso e devolve 0 em relogio regressivo/expirado; retry so de fase provada; falha de join/quiesce publica a fase antes de quarentenar; `finish_stop` recusa `stopped` com fase/scan pendente; `on_scan_lock(false)` => `retain_scan` (impede `stopped` e novo start): antes do join mantem `worker_join_pending` (join nao provado, retry refaz o join), depois do quiesce ACK preserva `listener_quiesce_pending` (retry rechecka o scan e reexecuta o quiesce idempotente) — nunca quarentena sem fase retomavel; `begin_start` emite as obrigacoes one-shot `discard_before_resume`/`publish_after_resume`. Teste host do TU real agora tem 151 checks, 0 falhas (ASan/UBSan manual tambem): NEG-WIFI-SEAM-08 fechado — scan-retain **antes** do join preserva `worker_join_pending`; **depois** do quiesce ACK preserva `listener_quiesce_pending`; o retry recheca o scan, quiesce idempotente e so entao `finish_stop`; `scan_retain_` so e limpo por `on_scan_lock(true)`; deadline novo no retry e nenhum `stopped` falso. O caminho real do manager chama scan antes de join/quiesce e retorna em `scan_retained` antes de wipe/radio/queue (W contract verifica). Limite: prova decisao/binding/ordem; NAO execucao FreeRTOS de fila/handlers/radio nem device. | REQ-PORTAL-06/09 (seam R2/R4; W integrado segue nao) |
| `components/cyberdeck/include/apps/runtime/cyberdeck_deinit_coordinator.h`, `components/cyberdeck/src/apps/runtime/cyberdeck_deinit_coordinator.cpp`, `tests/host/keymap/test_deinit_coordinator.cpp` | `cyberdeck_deinit::{quiesce, ports, state, result}` | D2b-2a/C: coordenador puro C++17 (sem ESP/FreeRTOS/LVGL) que o caller de UI chamara DEPOIS (ainda nao ligado). Portas injetadas: `now_us` monotonic + `quiesce_cat`/`quiesce_completion` bounded; um deadline unico cobre os dois workers (o segundo recebe o saldo recalculado) e saldo zero/relogio regressivo falha fechado sem chamar worker. `state.busy` (`std::atomic_flag`) da posse EXCLUSIVA via `test_and_set`: um concorrente (ou callback de worker que reentre) retorna `timeout` IMEDIATAMENTE, sem spin, sem relogio/deadline novo, sem ler provas e sem chamar worker; o dono mantem o flag e termina, e o caller pode retentar com budget novo. Nunca dois workers nem ACK duplicado, com clock congelado/regressivo. `ack` = ambos quiesceram (idempotente depois disso); `timeout` NAO chama teardown/free, retem filas/eventos/contexto/callbacks/LVGL alvo e marca `shutdown_sticky`; as provas `cat_quiesced`/`completion_quiesced` fazem o retry retomar do worker pendente sem repetir o que ja ACKou (sem falso reinit). `invalid` = portas ausentes e estado intocado. As assinaturas `void teardown()` dos workers NAO foram alteradas. Teste host com relogio/portas fake: **68 checks/0** cobre posse `atomic_flag` O(1) (loser `timeout` imediato, sem spin/leitura de provas), um ACK do dono + um timeout tipado, cat/completion chamados 1x, retry ACK sem workers, deadline/budget compartilhado, timeout cat/completion, zero budget/saldo, clock para tras, invalid, sticky e frozen clock (retorno imediato). Mutacao de ownership (flag removido) -> cat=2/completion=2 sem hang; mutacao do segundo budget -> completion 500 em vez de 380; ASan/UBSan e TSan 68/0. UI caller/boot/ESP/device permanecem fora. | REQ-PORTAL-06/09 (D2b-2a/C; W integrado segue nao) |
| `components/cyberdeck/include/apps/runtime/cyberdeck_ui_failure_ack.h`, `components/cyberdeck/src/apps/runtime/cyberdeck_ui_failure_ack.cpp`, `tests/host/keymap/test_ui_failure_ack.cpp`, `tests/host/keymap/test_ui_failure_ack_click.cpp` | `cyberdeck_ui_failure::{run, ports, state, result_info, stage, step, verdict}` | A1: coordenador PURO C++17 (sem ESP/FreeRTOS/LVGL, sem deinit/free/reboot) do ACK de falha de UI na ordem W (remove bounded do listener) -> K (stop tipado do keyboard) -> C (quiesce dos workers) -> D (drain NAO destrutivo dos cliques sinteticos) sob UM deadline monotonic (saldo recalculado por estagio; zero/relogio regressivo falha fechado sem chamar porta). D (NEG-CLICK-A1): `stage::click` ANEXADO ao fim do enum (valores 0..3 preservados), prova persistida `state.click_acked` e porta obrigatoria `ports::drain_clicks(context, saldo)`; o estagio roda SEMPRE (`present=true`), sem flag de presenca que possa gerar ACK falso — sem bridge os tres contadores estao em zero e o ACK e trivial; `ack->ack`, `timeout->timeout`, `invalid->invalid` (nunca ACK) e porta ausente em `ports` devolve `invalid` com estado intocado. Timeout em D retem jobs/UI, nao repete W/K/C ackados e nao faz retry automatico. `result_info` identifica `verdict{ack,timeout,invalid}`, o `stage` onde parou e o `step` do estagio. `state.shutdown_sticky` e sticky; provas `wifi_acked`/`keyboard_acked`/`workers_acked` fazem o retry retomar do pendente sem refazer ACK; presenca por recurso (`*_present`) pula estagio inexistente sem ACK falso; falha nunca avanca o estagio seguinte; `state.busy` (`atomic_flag`) da posse exclusiva 0-wait e concorrencia devolve `timeout` sem rodar estagio. Portas injetadas casam com os adaptadores reais (W `esp_err_t` bounded, K `stop_result`, C `result`). Testes host: `test_ui_failure_ack` (84 checks, ASan/UBSan; TSan limpo) cobre ordem, budget compartilhado, timeouts por estagio com retry, invalid, zero/relogio para tras, ausencia de recursos (sem ACK falso), concorrencia e idempotencia; `test_ui_failure_ack_click` (63 checks, alvo proprio no agregado, ASan/UBSan e TSan) cobre NEG-CLICK-A1-01..14 (ordem W->K->C->D, saldo da MESMA run — 2000/1700/1500/1400 no caso base —, ceiling sub-ms e saldo 0 sem chamada, `click_acked` sticky com retry so de D, invalid nunca ACK, porta ausente, D sempre presente com recursos ausentes, concorrencia, clamp/`UINT32_MAX`/relogio saturado e os `static_assert` de esquema). Mutacoes mortas: remover D (24 falhas), D antes de C (4), budget novo em D (4), presenca inventada (5). A1-28..32 binding e device/W integrado seguem ABERTOS (A0 nao alterado). | REQ-PORTAL-06/09 (A1 pure seam; nao integrado) |
| `components/cyberdeck/include/platform/display/cyberdeck_ui.h` (`ui_resource_presence`, `ui_resource_presence_snapshot`, `cyberdeck_ui_resource_presence`), `cyberdeck_service_ports` (`wifi_set_state_callback` tipado), `tests/host/keymap/test_ui_resource_presence_contract.py` | PRES (A1, presenca somente) | `cyberdeck_ui_init` marca `attempted` ANTES de cada start/registro e publica tri-state por recurso (W listener, K dispatcher, C cat/completion): sucesso => `present`, falha que pode ter alocado parcialmente => `unknown` (nunca `absent` por `*_ready=false`), `absent` so quando nao tentou. `ui_init_failed` congela o snapshot em `s_failure_presence`, exposto por `cyberdeck_ui_resource_presence()` (read-only, sem lock/LVGL; CONTRATO same-task/after-failure e fail-closed antes da falha — cross-task exige publicacao atomica futura). Boot preservado: o wrapper W devolve `esp_err_t` mas falha de registro NAO cria novo exit; K falso ainda falha o init; C falso mantem o comportamento. Nenhum stop/quiesce/destroy/coordinator A1 sob o display lock; binding em `app_main` ABERTO. | REQ-PORTAL-06/09 (PRES; A1 nao integrado) |
| `main/app_main.cpp` (binding A1), `cyberdeck_ui.{h,cpp}` (`cyberdeck_ui_remove_wifi_listener`, `cyberdeck_ui_stop_keyboard_dispatcher`), `tests/host/keymap/test_ui_failure_binding_contract.py` | binding A1-28..32 | No erro de `cyberdeck_ui_init` (mesma app_main task): `imu_reader_stop_lvgl()` sob o display lock, UM `bsp_display_unlock()`, `imu_reader_stop_sensor()` fora do lock, leitura do snapshot PRES congelado e `cyberdeck_ui_failure::run` com UM budget monotonic (`k_a1_ack_budget_ms = 2000`) fora do lock, usando adapters W (`wifi_mgr_remove_state_callback_bounded`, ESP_OK inclui absent) -> K (`dispatcher.stop` TIPADO; invalid nunca vira ACK) -> C (`cyberdeck_deinit::quiesce` com `cyberdeck_cat_worker_quiesce`/`cyberdeck_completion_worker::quiesce` e estado persistente) -> D (`a1_drain_clicks` sobre `cyberdeck_display_click::drain_pending(saldo)` do injector, com o MESMO saldo e sem novo relogio; mapa explicito `ack->ack`, `timeout->timeout`, `invalid->invalid`). Presenca: `absent` so provado; `unknown`/tentado mapeia para presente fail-closed; sem snapshot confiavel (getter false) TODOS os recursos entram como presentes (A1-32b, nunca pula W/K/C). Estados `s_ui_failure_ack`/`s_deinit_state` persistem no boot falho (sem retry automatico, sem reset) e NADA e destruido (nem com ACK total — B separado): sem `destroy_ui_resource_handles`/`ui_deinit`/teardown/free; o drain de cliques e somente leitura de contadores (fence sticky 0-wait) e timeout retem jobs/alvos para retry manual. Log tipado `outcome/stage/cause`. | REQ-PORTAL-06/09 (A1 binding; B/W integrado seguem nao) |
| `components/cyberdeck/src/platform/display/cyberdeck_wifi_indicator.cpp` | `cyberdeck_wifi_indicator_is_lit` | Regra pura: claro somente com `enabled && connected && has_ip`. |
| `components/cyberdeck/src/platform/display/cyberdeck_wifi_icon.cpp` | layout, criacao, resize e cor do icone | Desenha tres arcos e ponto; recalcula posicao em resize. |
| `components/cyberdeck/src/platform/display/cyberdeck_screen_protection.cpp`, `components/cyberdeck/include/platform/display/cyberdeck_screen_protection.h` | `parse_timeout_minutes`, `state`, `persisted_timeout` | Politica pura host-testavel: timeout padrao de 2 min, faixa inclusiva 0..1440, zero desabilitando sem perder o ultimo valor positivo, restauracao dos dois campos e transicao on/off no limite exato de inatividade. |
| `components/cyberdeck/src/platform/display/cyberdeck_battery_view.cpp`, `components/cyberdeck/include/platform/display/cyberdeck_battery_view.h` | `power_glyph`, `input`, `presentation`, `clamp_percentage`, `from_snapshot`, `resolve` | View pura do indicador de energia do header, sem ESP-IDF, FreeRTOS, LVGL, I2C, NVS ou BSP. Mapeamento de estado de política + disponibilidade + corrente INA + percentual para visivel/percentual/glyph: indisponivel ou `unknown` fica oculto, `absent` fica visivel com glyph externo e sem percentual, e somente corrente INA abaixo de -`current_uncertainty_ma` autoriza glyph de carga; fora disso usa glyph de bateria. `state`/`CHG_STAT` continuam evidência da política de proteção, mas não determinam o glyph visual. Ausencia precede a apresentação e o nível nunca vem do glyph. |
| `components/cyberdeck/src/platform/display/screen_off.cpp`, `components/cyberdeck/include/platform/display/screen_off.h` | `screen_off_init`, `screen_off_turn_on`, `screen_off_turn_off`, `screen_off_is_active`, `screen_off_set_timeout_minutes`; `cyberdeck_screen_off_detail::{active_snapshot,publish_active}` | Adaptador LVGL/BSP da protecao de tela: timer de 1 s, duplo toque para religar, consulta do estado apagado para a UI consumir a primeira tecla física como wake, comandos `screen on|off|timeout`, restauracao NVS antes do timer e persistencia enfileirada para uma task dedicada (fora da task LVGL) do timeout efetivo e do ultimo valor positivo, com zero pausando/desabilitando o timer. `s_active` e atomic e todo acesso usa o seam load-acquire/store-release; `s_state` permanece LVGL-owned. `test_screen_off_active.cpp` sincroniza o início dos acessos concorrentes ao seam e exercita-o sob TSan (`test_screen_off_active_tsan`). |
| `tests/host/keymap/test_wake_key_contract.py` | REQ-WAKE-KEY-01/02 / AC-WAKE-KEY-01/02/03 | Contrato estrutural do guard de wake: extrai o corpo real de `on_keyboard_event` da UI de produção e fixa que `ui_ingress_open()` é a primeira instrução acionável e retorna de imediato (UI parcialmente inicializada ou fechada falha fechada para qualquer origem, sem depender de `origin`); com a UI pronta, `screen_off_is_active()` é o primeiro comportamento acionável depois desse guard (somente comentários e `(void)origin;` podem precedê-lo), `screen_off_turn_on()` é chamado quando a tela está apagada e o `return` do wake precede `local_key`, `insert_physical_text`, `portal_input_allowed` e o modal de OTA (a tecla não executa ação normal), e o caminho normal com o fence por origem (physical/remote) permanece depois do wake. A UI não é linkável no host (LVGL/BSP/NVS/FreeRTOS); o contrato inspeciona a fonte de produção. Alvo `test_wake_key_contract` no agregado `make test`. |

A UI nao possui mais o console: `s_shell_app` referencia
`cyberdeck_shell_app::global_application()`, o `cyberdeck_ui_init` empresta o
host de sessao (`attach_console`) antes de qualquer entrada ou prompt, e o
teardown chama `detach_console` para que o supervisor libere o console e
apague o passkey. `compose_console_line()` e a unica
fonte de estado de superficie (SSH conectado, senha pendente, ownership de
BLE/Wi-Fi e cwd) e entrega tudo a `s_shell_app.compose_line(surface)`, que
 devolve a linha ajustada e o cursor ja clampado; `render_terminal` aplica
`view.text()` e `view.cursor_chars()` sobre o scrollback sem acrescentar LF
  artificial, e
`TERMINAL_LIMIT` deriva de `cyberdeck_shell_console::k_terminal_limit` com
`static_assert` contra `cyberdeck_edit_line::limit`, de modo que scrollback,
prompt e linha nao podem divergir do limite de 12288 bytes. As antigas
facades locais `sync_editor`/`sync_line`/`execute_line` foram removidas: entrada
e submissao passam apenas pela aplicacao.

O header usa grade direta 30/40/30 para titulo, relogio e celula direita. A
celula direita renderiza Bluetooth antes do Wi-Fi antes da bateria; o glyph
Bluetooth (`s_ble_status` dentro da celula wrapper `s_ble_cell`,
`LV_SYMBOL_BLUETOOTH`/`U+F293`) fica visivel somente enquanto
`cyberdeck_ble::state_machine::is_connected()` e verdadeiro (estado inicial
oculto, atualizado em `process_ble_events` a cada 100 ms apos `advance_time`,
sem sobreposicao pois a celula usa `LV_SIZE_CONTENT` x 42, layout none,
`flex_grow=0`, padding 0 e pad direito de 4 px com fundo transparente); o
glyph interno usa tamanho content e `lv_obj_set_y` com a constante nomeada
`CYBERDECK_BLE_HEADER_Y_OFFSET` para centralizar visualmente no eixo do
Wi-Fi (correcao do desalinhamento ~10 px do label direto de 42 px); a bateria mantem tres labels:
icone, percentual base e overlay bold. O grupo apenas aplica o que a
  view pura `cyberdeck_battery_view` decidiu: glyph de carga somente quando
  `current_ma < -current_uncertainty_ma`, glyph constante de bateria mais
  percentual nas demais fontes com pack (`battery`/`external`), glyph externo sem
percentual em `absent` e grupo oculto quando a leitura e invalida ou o estado e
`unknown`. O nivel nunca e escolhido pelo percentual. O filho Wi-Fi ocupa a
largura compacta derivada de
`CYBERDECK_WIFI_ICON_RADIUS_2` e
`CYBERDECK_WIFI_ICON_DEFAULT_THICKNESS` (`2 * (raio + espessura)`, ~34 px), a
bateria usa `LV_SIZE_CONTENT` com `pad_left` de 11 px (gap visual Wi-Fi→bateria
de 15 px), ambos definem `flex_grow=0`, a celula BLE usa
`LV_SIZE_CONTENT` e a celula direita usa
`LV_FLEX_ALIGN_END` com gaps pequenos (0–4 px nos demais intervalos). Nao exibe SSID nem estado
SSH. Estados SSH vao para o terminal e event log; diagnostico Wi-Fi e obtido
pelo comando `wifi` e pela auditoria local.

Harness diagnóstico de codec (sem alterar produção; ciclo 2):
`tests/host/keymap/test_music_codec_i2s_vendor.cpp` compila/linka os TUs
vendorizados `audio_codec_data_i2s.c` e `esp_codec_dev.c` contra
`music_codec_i2s_shim/`, reutilizando headers de interface do componente.
O fake expõe channel-active, trace ordenado e falhas injetáveis em disable,
slot, clock e enable. Os alvos focados executam o fork local: o alvo
`test_music_codec_i2s_vendor` caracteriza/controla o comportamento corrigido
atual, não uma baseline upstream; `test_music_codec_i2s_vendor_acceptance`
verifica ordem, falhas e rollback/cleanup via APIs reais de open/close.
Nenhum deles executa ou compara o pacote upstream sem patch; esse comportamento
foi estabelecido por inspeção prévia de fonte, não por estes testes. Ambos são
focados, fora do agregado e sem artefatos de produção. A matriz fica em
`tests/host/keymap/music_traceability.md`.

### Shell local (Etapa 6 concluida)

| Arquivo | Simbolos/contrato | Papel |
| --- | --- | --- |
| `components/cyberdeck/src/apps/shell/cyberdeck_local_shell.cpp` | classe `cyberdeck_local_shell`; `cyberdeck_local_shell_cat`; `recover_save_sidecars` | Shell confinado ao root virtual `/`; `host_root` continua sendo o ponto fisico do SD (montado em `/sdcard`), e `/sdcard` e descendentes sao rejeitados no namespace virtual. Tokenizer manual byte-a-byte bounded para espacos/tabs; implementa `pwd`, `cd`, `ls`, `cat`, `touch`, `mkdir`, `rm`, `rmdir` e ajuda. A ajuda e as opcoes `-h`/`--help` consomem o catalogo compartilhado sem listas literais locais. A API cat-specific usa as mesmas regras de cwd/caminho, strings bounded e descritores confinados, sem `fs::path`, retorna output heap-backed, limita arquivos a 12288 bytes e chunks de 1024, e e usada pelo worker sem construir o shell geral. `recover_save_sidecars` enumera somente `<root>/data`, valida destinos confinados em `/data`, restaura `.rollback` somente quando o destino esta ausente, preserva como ambiguous qualquer rollback com destino existente, nunca publica `.tmp` e mantem diagnostico/idempotencia. |
| `components/cyberdeck/src/apps/shell/cyberdeck_cat_worker.cpp`, `components/cyberdeck/include/apps/shell/cyberdeck_cat_worker.h` + `tests/host/keymap/test_cat_worker.cpp`, `test_cat_start_teardown_start_contract.py` | `cyberdeck_cat_worker_process_request`, `cyberdeck_cat_worker_bind_sd_io`, `cyberdeck_cat_worker_start`, `cyberdeck_cat_worker_enqueue`, `cyberdeck_cat_worker_teardown`, `cyberdeck_cat_worker_pause_for_portal`, `cyberdeck_cat_worker_resume_after_portal`, `cyberdeck_cat_worker::with_read_lease` | Worker FreeRTOS com fila bounded e stack 6144 para o `cat` específico; `with_read_lease` mantém lease READ durante a operação real e falha fechado sem lease. `start` drena o semáforo de stop antigo, cria geração nova; `teardown` junta a task antes de liberar fila/root/callback e invalida callbacks tardios. O poweroff usa `quiesce` com `s_shutdown` permanente. Para o portal, `pause_for_portal` fecha admissão antes do join sem marcar shutdown; `start`/`enqueue` recusam enquanto pausado, inclusive na rechecagem sob mutex antes de enfileirar. `resume_after_portal` só libera a pausa com SD normal OPEN sem grant/falha, task/fila/callback ausentes e nenhum shutdown; o dono UI ainda deve chamar `start` novamente. A retomada ainda não tem binding de produção. |
| `tests/host/keymap/cat_io_traceability.md` | TEST-FIXTURES-01..03, TEST-CAT-01..05 | Matriz TEST → AC-FIXTURES/AC-CAT para fixtures com coordinator, incluindo local shell com gate CLOSED fail-closed, lease callback/drain/gate/falha e delegação ESP → helper → cat real. Os testes do worker cobrem também cat vazio e rejeição oversized (12289 bytes), além da saída normal e confinamento. |
| `components/cyberdeck/include/apps/shell/cyberdeck_local_shell.h` | API do shell local | Contrato usado pela UI e testes. |
| `components/cyberdeck/include/apps/shell/cyberdeck_shell_help.h` | `cyberdeck_shell_help::kCatalog`, `cyberdeck_shell_help::text`, `cyberdeck_shell_help::command_text`, `format_app_entry` | Catalogo header-only puro e host-linkable mantém a tabela única ordenada dos 12 comandos legados `[terminal]`; o cálculo de capacidade de cada linha inclui o indent da usage e coincide com os bytes efetivamente formatados. `format_app_entry` apresenta comandos dinâmicos de manifests registrados como `[app]` em cabeçalho próprio e descrição indentada na linha seguinte, na composição da sessão. Não inclui dependência do runtime. |
| `tests/host/keymap/test_save_sidecar_recovery.cpp`, `save_sidecar_traceability.md`, `test_boot_sequence.py` | `TEST-SIDECAR-API` (B01-B05), `TEST-BOOT-SEQUENCE` | Teste comportamental host da API real de recuperação com layout real `<root>/data`: rollback restaurado/idempotente, fixture de regressão para scan apenas da raiz e confinamento (sidecar fora de `/data` intocado), destino ambíguo preservado, `.tmp` intocado, rejeição de symlink/traversal e diagnóstico action/stage/errno/falha de validação/enumeração. Contrato estrutural confirma a chamada após montagem e validação do SD em `app_main`. `save_sidecar_traceability.md` mapeia REQ/AC e casos B01-B05. O alvo declara dependências da VFS e da matriz de rastreabilidade. |
| `components/cyberdeck/include/apps/shell/cyberdeck_vfs_namespace.h`, `components/cyberdeck/src/apps/shell/cyberdeck_vfs_namespace.cpp` | `cyberdeck_vfs_namespace::at`, `resolve`, `backend_for`, `backend_kind`, `is_filesystem_backend`, `is_mutable_backend`, `is_null_device`, `path_kind` | Catalogo compilado fixo e resolver puro bounded dos cinco namespaces (`/apps`, `/data`, `/dev`, `/tmp`, `/system`). `backend_for` centraliza a classificação em `metadata`, `filesystem`, `null_device` ou `invalid`; o shell usa essa política única para separar metadados, backends físicos e a interface `/dev/null`. `/data` mapeia para `<host_root>/data` e permite apenas mutacoes confinadas do shell; `/system` permanece readonly em `<host_root>/system`; `/dev/null` e uma interface virtual vazia e bounded, sem abrir o `/dev` fisico; `/apps` e `/tmp` continuam metadata-only. A raiz `/data` nao pode ser removida. |
| `components/cyberdeck/src/apps/shell/cyberdeck_shell_utils.cpp`, `components/cyberdeck/include/apps/shell/cyberdeck_shell_utils.h` | `cyberdeck_help_text`, `cyberdeck_command_help_text`, `cyberdeck_parse_command` | Parser reduzido a `help`, `clear`, `app`, vazio e desconhecido; os seis comandos migrados e os subcomandos de Wi-Fi/survey saíram daqui e vivem nos manifests de console. |
| `tests/host/keymap/contracts/cyberdeck_help.h` | `kUnifiedHelpText` | Golden/fixture compartilhado para `test_shell_utils` e `test_help_unification`, atualizado para incluir a linha `wifi [search|saved|audit|survey]` e a descrição de survey; preserva igualdade, ordem e estrutura do catálogo (38 linhas = 12 tags + 26 indentadas), sem os seis comandos migrados. Não é produção. |
| `tests/host/keymap/test_help_unification.cpp` | paridade de `help`, `help -h` e `help --help`; catalogo legado unico de 12 blocos (38 linhas); `TEST-HELP-HIERARCHY-02`; `TEST-HELP-APP-HIERARCHY-01/02` | Teste comportamental host que liga `cyberdeck_shell_utils.cpp` e `cyberdeck_local_shell.cpp`, sem hardware; compara cada formatter de entry com texto esperado e confere tamanho renderizado contra o helper (nunca `std::string::capacity()`); o help de cada comando local (`-h`/`--help`) compara o bloco completo do catalogo. Verificacao estrutural independente (sem auto-comparacao de substring da propria linha): o comando derivado do header `[terminal]` em coluna 0 abre a usage row indentada, a descricao apos ` - ` nao e vazia, cada linha de parametro fica exatamente um nivel de indentacao abaixo com explicacao `:`, e usage/header sao unicos no catalogo. `TEST-HELP-APP-HIERARCHY-01` fixa o formato hierarquico de `format_app_entry` (header `<cmd> [app]` + descricao indentada); `TEST-HELP-APP-HIERARCHY-02` verifica independentemente o bloco hierarquico, a tag `[app]`, a ausencia de colisao legada e a saida dinamica integral. |
| `tests/host/keymap/help_unification_contract.py` | contrato estrutural do catalogo | Impede listas literais independentes em `cyberdeck_shell_utils.cpp`, `cyberdeck_local_shell.cpp`, `cyberdeck_ui.cpp` e `cyberdeck_shell_session.cpp`; o padrão detecta cabeçalho `[terminal]`/`[app]`, linha de uso indentada com ` - `, linha de parâmetro indentada com `:` e tabela `entry` multi-linha, com controles positivo/negativo determinísticos. |
| `tests/host/keymap/help_traceability.md` | matriz REQ-HELP-01..04 -> TEST | Mapeia hierarquia header/usage (REQ-HELP-01), explicacao de parametros (REQ-HELP-02), ordem canônica/38 linhas (REQ-HELP-03) e catalogo unico/paridade (REQ-HELP-04) para TEST-HELP-HIERARCHY-01/02, TEST-HELP-CAT-PINNED, TEST-HELP-ORDER-01/ROWS-01, TEST-HELP-CMD-01/CMD-BLOCKS, TEST-HELP-PARITY, TEST-HELP-GOLDEN e TEST-HELP-APP-HIERARCHY-01/02 (formato hierarquico do formatter dinâmico `[app]`). Registra as contagens do snapshot (shell utils 348, help unification 413, BLE parser 68) e os limites host-only, incluindo o CMD1 manual ainda pendente. |
| `components/cyberdeck/src/apps/shell/cyberdeck_history.cpp` | classe `cyberdeck_history` | Historico limitado a 64 linhas, com navegacao e duplicatas preservadas. |
| `components/cyberdeck/src/apps/shell/cyberdeck_edit_line.cpp` | classe `cyberdeck_edit_line` | Linha UTF-8, cursor, backspace, Enter e comportamento por sessao; o eco local do MENU recebe o cwd capturado antes da execucao e forma `<cwd>$ <comando>\n`, sem alterar o payload. |

### Runtime de aplicações compiladas

Lifecycle diagnostics: `cyberdeck_app_runtime.cpp` preserves the bounded last
error restored for each application, exposes it as `last_error` in `app info`,
and emits structured bounded logger events for start, stop, failure and timeout.
A new start attempt clears diagnostics from the previous attempt; a successful
hook then leaves no stale `last_error`, unless the current hook exceeded its
lifecycle budget and records a fresh timeout. `test_app_runtime` covers recovery
from `failed` to `running` and verifies that `app info` reports `last_error: none`.

Recovery clear is an explicit acknowledgement of the current interrupted boot:
`clear_safe_mode` clears the latch, `boot_pending`, and interruption count in one
persisted transition. This prevents the reset caused by closing/reopening the
USB Serial-JTAG connection from counting the just-cleared safe-mode boot as a
new interruption. The pure policy test and Phase 10 contract cover the atomic
transition.

Foreground execution is exclusive: the runtime tracks `active_foreground`, and
`switch_foreground` completes the previous app's teardown (including dependent
apps) before starting the next. Command dispatch uses the same activation path;
`start_all` does not eagerly start foreground apps. The shell/console owner stays
protected from self-deactivation by the foreground switch API and by
`stops_console_owner`; explicit stop/restart reject owner-destroying cascades,
and `stop_all` skips protected applications while stopping unrelated apps and
reports an incomplete stop. `test_app_runtime` covers these paths as well as
switch, failed teardown/start, restart and command-driven activation.
The console owner itself cannot be reactivated through `switch_foreground` from
its own command channel, so a shell command cannot tear down its only control
surface. The device check remains blocked by the persistent recovery latch.

Command help metadata: `manifest::command_help_entries` in
`cyberdeck_app_runtime.h` aligns usage/parameter text with declared commands;
`cyberdeck_shell_session.cpp` renders it for `<command> help` without starting
an app or dispatching. Editor, demo, and netdiag manifests supply their current
command contracts; unannotated commands retain the generic fallback. Editor
shortcuts remain interactive documentation, not shell commands.

| Arquivo | Simbolos/contrato | Papel |
| --- | --- | --- |
| `components/cyberdeck/include/apps/runtime/cyberdeck_app_logger.h`, `components/cyberdeck/include/apps/runtime/cyberdeck_app_runtime.h`, `components/cyberdeck/src/apps/runtime/cyberdeck_app_runtime.cpp` | `cyberdeck_apps::logger`, `manifest`, `application`, `runtime`, `result`, `app_state`, `app_type` | Supervisor bounded de até 20 aplicações compiladas. O manifesto declara `api_version`, tipo, dependências, recursos, capacidades, stack, fila e comandos. Mantém estados `registered`/`starting`/`running`/`stopping`/`failed`, resolve dependências declaradas em ordem determinística, mede o tempo dos hooks, registra diagnóstico da última falha, expõe metadados em `app info` e implementa restart/stop-all. `manifest::owns_console` marca a aplicacao que possui o unico console de usuario, e `runtime::stops_console_owner(id)` percorre a arvore de dependentes com marcadores visitados (bounded contra ciclos) para recusar qualquer `app stop` cuja cascata em `stop_index` alcance o dono do console: dependentes sao parados antes do alvo, entao `app stop <dependencia do shell>` destruiria o console sem nunca nomea-lo e bloquearia toda a entrada ate um reboot. A protecao tambem se aplica a `stop_application` e `restart_application`; `stop_all` pula alvos protegidos, continua parando apps alheios e retorna false quando algo foi retido ou falhou. O estado segue o retorno real do hook: como os hooks são síncronos e não podem ser preemptados, o estouro pós-retorno de `lifecycle_timeout_ms` é apenas diagnóstico (`start hook timeout`/`stop hook timeout`) e não troca o estado para `failed`, o que impede bloquear dependentes de um serviço lento. Os limites efetivos ficam nos joins cooperativos bounded dos serviços. `application::init()` e `application::teardown()` formam hooks completos com defaults compatíveis com `start()`/`stop()`. `runtime::set_logger()` injeta a porta de logging em cada aplicação registrada e `runtime::app_logger()` permite que compositores consumam o serviço sem incluir o backend de plataforma. O parser continua whitespace-only e limitado a 256 bytes/8 tokens. |
| `components/cyberdeck/include/apps/runtime/cyberdeck_window_manager.h`, `components/cyberdeck/src/apps/runtime/cyberdeck_window_manager.cpp` | `cyberdeck_window_manager::manager`, `view_context`, `surface_state`, `view_status` | Politica pura e bounded da Fase 8: no maximo 8 superficies e 8 notificacoes FIFO, gera contextos opacos com geracao monotona, centraliza foco, invalida/quiesce superficies em teardown (inclusive foco e notificacoes), preserva ownership sem que uma nova superficie antecipe o fallback durante teardown e rejeita handles expirados, overflow e notificacoes oversized sem depender de LVGL, ESP-IDF ou FreeRTOS. |
| `components/cyberdeck/include/apps/runtime/cyberdeck_app_facades.h`, `components/cyberdeck/src/apps/runtime/cyberdeck_app_facades.cpp` | `display_facade`, `input_facade` e facades de network/BLE/Serial/Screenshot/event log/clock/bateria | Fachadas tipadas da Fase 9. Cada operacao revalida o grant; display e input usam exclusivamente `view_context` e o window manager, enquanto os demais recursos expõem somente presença autorizada, sem singleton ou handle de plataforma. A storage facade vive exclusivamente em `cyberdeck_app_storage.h`. |
| `components/cyberdeck/include/apps/runtime/cyberdeck_app_storage.h`, `components/cyberdeck/src/apps/runtime/cyberdeck_app_storage.cpp` | `storage_facade::bounded_read`, `read_result` | API SDK pública de leitura com buffer pertencente ao chamador, EOF/erro explícitos e limite de 12288 bytes; usa internamente a operação `cat` já confinada, sem expor detalhes de filesystem. |
| `components/cyberdeck/include/apps/runtime/cyberdeck_app_logger.h`, `components/cyberdeck/src/apps/runtime/cyberdeck_app_logger.cpp` | `logger::event`, `logger::write` | Porta SDK com níveis tipados, tag/payload de tamanho fixo e rejeição de campos sensíveis; o adaptador `event_log_logger` preserva o lifecycle e o backend persistente existente. |
| `components/cyberdeck/include/apps/runtime/cyberdeck_command_catalog.h`, `components/cyberdeck/src/apps/runtime/cyberdeck_command_catalog.cpp` | `command_catalog::build`, `dispatch` | Catálogo bounded derivado dos manifestos compilados; dispatch retorna nulo para comandos legados, preservando o parser do shell. O runtime encaminha o token declarado, inclusive `edit`, preserva os argumentos de `edit <arquivo>` e inicia de forma lazy/idempotente o app `foreground` antes do execute pelo caminho normal de dependências, grants e lifecycle; falha de start rejeita o comando, enquanto apps `service` não são auto-iniciados. |
| `components/cyberdeck/include/apps/runtime/cyberdeck_app_runtime.h`, `components/cyberdeck/src/apps/runtime/cyberdeck_app_runtime.cpp` | `resource`, `grant`, `runtime::app_grant`, `application::app_grant`, `runtime::inspect_sd_package`, `resource_from_name` | Autoridade bounded de grants: valida recursos declarados no manifesto (desconhecidos/duplicados/overflow recusados), reserva quotas fixas de resources/grants no registro e em cada start, valida assets compilados sem bloquear catálogo vazio, separa capabilities metadados, cria geração por ciclo e revoga geração/grant somente após teardown bem-sucedido (falha de join preserva grant até retry). Mutex curto serializa valid/allows, publicação/cópia do grant da aplicação e as transições de estado observadas por grants; não é mantido durante hooks, logging ou quota operations. Falhas de init/start invalidam sob o mesmo lock; restart recebe geração nova. TEST-GRANT-01..08 planejados pelo tester cobrem linearização, falhas, cópias e concorrência/TSan. Limite de 20 aplicações (18 registradas), derivado de `k_max_applications` no teste de capacidade. `application::reset_session_state()` (default no-op) e `runtime::reset_session_states()` restauram configuração por sessão quando o console é criado. A fronteira SD expõe somente validação de metadata/data e nunca instalação ou execução. |
| `tests/host/keymap/grant_traceability.md` | `REQ/AC-GRANT-01..05` → `TEST-GRANT-01..08` | Matriz de rastreabilidade da validação isolada de grants, incluindo cenários comportamentais e execução ThreadSanitizer. |
| `components/cyberdeck/include/apps/runtime/cyberdeck_resource_catalog.h`, `components/cyberdeck/src/apps/runtime/cyberdeck_resource_catalog.cpp` | `resource_catalog`, `compiled_resources`, `asset_metadata`, `verify_asset` | Catálogo readonly de até 16 assets compilados, com metadados estáticos, lookup por índice/ID, checksum e ausência fail-closed. O registro dos system apps faz diagnóstico bounded e não bloqueia boot quando o catálogo está vazio; não possui mutação, backend de escrita ou caminho de código executável. |
| `components/cyberdeck/include/apps/runtime/cyberdeck_sd_package.h`, `components/cyberdeck/src/apps/runtime/cyberdeck_sd_package.cpp` | `sd_package`, `sd_package_metadata`, `sd_package_view` | Validador host-testável de pacote SD somente para dados/assets: `format_version` compatível, versão, nome, tamanho máximo de 12288 bytes e checksum FNV-1a. Ausente, corrompido ou incompatível é rejeitado; o módulo não instala nem interpreta conteúdo e o system-app registry apenas diagnostica a ausência opcional. |
| `tests/host/keymap/test_sd_package.cpp` + `tests/host/keymap/sd_package_traceability.md` + `tests/host/keymap/Makefile` | `test_sd_package`, `REQ-COV-01`/`AC-COV-01` | Teste comportamental liga o TU real `cyberdeck_sd_package.cpp`; cobre vetores FNV-1a de referência, entradas nulas/vazias, tipos media_type aceitos/rejeitados e regras independentes de `validate`, incluindo limites de tamanho e checksum. Alvo `make test_sd_package` com cobertura está listado em `BINS`/`clean` e incluído em `make test`, evitando execução de binário stale; cobertura focada: 26/26 branches. A matriz rastreia requisitos aos cenários TEST-SDP. |
| `tests/host/keymap/test_resource_catalog.cpp` + `tests/host/keymap/resource_catalog_traceability.md` + `tests/host/keymap/Makefile` | `test_resource_catalog`, requisitos de catálogo de recursos | Teste comportamental liga o TU real `cyberdeck_resource_catalog.cpp`; cobre lookup bounded por índice/ID, metadados, checksum e ausência fail-closed. Alvo com cobertura está listado em `BINS`/`clean` e incluído em `make test`, evitando execução de binário stale; cobertura focada: 16/16 branches. A matriz registra a rastreabilidade e os limites da evidência host. |
| `components/cyberdeck/include/apps/runtime/cyberdeck_app_quota.h`, `components/cyberdeck/src/apps/runtime/cyberdeck_app_quota.cpp` | `quota_limits`, `quota_usage`, `quota` | Quotas explícitas e fixas para resources/grants, stack, fila, bounded read, logger, output e lifecycle. O runtime reserva resources/grants por manifesto no registro e em cada ciclo de start; `revoke()` é chamado em arrays de `k_max_applications` (20) antes e depois do teardown, incluindo falhas de init/start, com geração monotônica para invalidar ciclos anteriores. |
| `components/cyberdeck/include/platform/display/cyberdeck_window_manager_adapter.h`, `components/cyberdeck/src/platform/display/cyberdeck_window_manager_adapter.cpp` | `cyberdeck_window_manager_adapter::adapter`, `global` | Unico adaptador dono da raiz LVGL composta pelo screen, barra de sistema persistente e area de conteudo; root e barra têm rolagem, scrollbar e chaining desligados, a barra e chrome preto sem borda/padding com 42 px fixos, enquanto a politica pura continua separada e cada app recebe somente `view_context`. A UI existente usa a area de conteudo e registra a superficie do shell, removendo-a antes do teardown para invalidar callbacks tardios. |
| `components/cyberdeck/include/apps/demo/cyberdeck_demo_app.h`, `components/cyberdeck/src/apps/demo/cyberdeck_demo_app.cpp` | `cyberdeck_apps::demo_application` | Aplicação headless de prova, registrada junto aos system apps, com manifesto, lifecycle e comando `demo`. |
| `components/cyberdeck/include/apps/system/cyberdeck_system_apps.h`, `components/cyberdeck/src/apps/system/cyberdeck_system_apps.cpp` | `cyberdeck_system_apps_register`, `cyberdeck_system_apps_start_logging`, `cyberdeck_system_apps_start`, `cyberdeck_system_apps_start_safe_mode`, `service_application`, `event_log_logger`, `make_manifest` | Registro fixo dos system apps do Tab5, incluindo `cyberdeck.event_log`. R3: `stop_screenshot` e o unico owner do slot de listener do screenshot e usa UM deadline monotonic (`esp_timer_get_time` + `remaining_ms()`, orcamento `k_screenshot_lifecycle_timeout_ms` = 1000, casado com o lifecycle do manifesto): `wifi_mgr_remove_state_callback_bounded(screenshot_server_wifi_state, nullptr, remaining_ms())` e o `screenshot_server_stop(remaining_ms)` dividem o MESMO saldo; so `ESP_OK` (inclui absent, idempotente no bounded) autoriza o server stop; timeout/reentrante/invalido/saldo zero retornam false imediatamente sem server stop, retendo task/fila/mutex/HTTP handlers/contexto e o `running_` do app (retry), sem `esp_restart`. `service_application::stop` e `runtime::stop_index` mantem o app running/quota quando o hook falha. O adaptador `event_log_logger` implementa a porta `cyberdeck_apps::logger` e encaminha ao backend persistente; o supervisor injeta essa porta ao registrar as aplicações. `cyberdeck_system_apps_start_logging` inicia o logger antes do restante do boot, `cyberdeck_system_apps_start` delega a ordem dos demais apps ao supervisor via `start_all`, e `cyberdeck_system_apps_start_safe_mode` tenta toda a superfície permitida (event log, shell e Serial-JTAG), registra cada falha no recovery e retorna erro sem abortar nem iniciar serviços proibidos. `make_manifest` declara tipo, dependências, recursos, capacidades, stack, fila e orçamento de lifecycle por app (Wi-Fi usa 8 s, pois `wifi_mgr_start()` leva ~2,7 s para subir o radio C6 e o storage SD). SSH, BLE, Serial e Screenshot possuem stop idempotente com joins bounded; Wi-Fi expõe `wifi_mgr_stop()` com join dos dois workers, cancelamento de timers/callbacks e quarentena fail-safe. |
| `components/cyberdeck/include/apps/system/cyberdeck_time_sync.h`, `components/cyberdeck/src/apps/system/cyberdeck_time_sync.cpp` + `tests/host/keymap/time_sync_traceability.md` | `cyberdeck_time_sync_start`, `cyberdeck_time_sync_stop`, `cyberdeck_time_sync_boot_ready` | System app assíncrono `cyberdeck.time_sync`, dependente de Wi-Fi: após o checkpoint de boot e somente com conexão + IP agenda uma única tentativa por token, primeiro em `https://timeapi.io/api/time/current/zone?timeZone=UTC`, com fallback em `https://worldtimeapi.org/api/timezone/Etc/UTC` somente para falha de transporte/HTTP/corpo/parser. Ambas usam CA bundle oficial, timeout independente de 4000 ms e corpo bounded a 2048 bytes; a primeira valida JSON com `year`, `month`, `day`, `hour`, `minute`, `seconds`, `timeZone == UTC`, tipos numéricos e data válida, enquanto o fallback preserva `timezone == Etc/UTC` e `utc_datetime` com fração opcional. Nenhum caminho altera o clock antes da validação; somente `settimeofday` bem-sucedido produz o evento `time_sync`/`success` depois do `fsync` real em `events.log`, sem fallback após tentativa válida de atualização. A task assíncrona (stack de 16384 bytes), criada com `xTaskCreateWithCaps` e encerrada com `vTaskDeleteWithCaps`, callback, token por conexão e teardown são idempotentes/quiescentes; stop é observado entre as duas tentativas e o orçamento de lifecycle cobre ambas sem bloquear boot. O caminho crítico usa fila durável prioritária bounded, retry limitado e diagnóstico de backpressure; a projeção textual é best-effort. A matriz em `time_sync_traceability.md` mantém REQ/AC -> TEST, distinguindo host de TEST-TIME-10 manual. | REQ-TIMELOG-01..04, AC-TIMELOG-01..04 |
| `components/cyberdeck/include/apps/system/cyberdeck_recovery_policy.h`, `components/cyberdeck/src/apps/system/cyberdeck_recovery_policy.cpp` | `cyberdeck_recovery::state`, `begin_boot`, `commit_ready`, `record_error` | Politica pura e bounded de recovery: blob versionado conceitualmente, tentativa pendente, tres boots interrompidos, latch de safe mode e ultimo erro por app. Nao depende de ESP-IDF/NVS. |
| `components/cyberdeck/include/apps/system/cyberdeck_recovery.h`, `components/cyberdeck/src/apps/system/cyberdeck_recovery.cpp` | `cyberdeck_recovery::init`, `safe_mode`, `commit_ready`, `clear_safe_mode`, `record_app_error` | Adaptador NVS da politica. Usa o namespace NVS `cyberdeck_rec` (limite de 15 caracteres; distinto do namespace C++), persiste a tentativa antes do startup e o checkpoint somente no fim; falha, corrupcao ou indisponibilidade nao dispara `nvs_flash_erase`. O adapter real é ligado no host via `test_recovery_runtime.cpp` com NVS fake; é coberto e removido da allowlist de coverage. |
| `components/cyberdeck/include/apps/system/cyberdeck_service_ports.h`, `components/cyberdeck/src/apps/system/cyberdeck_service_ports.cpp` | `cyberdeck_apps::service_ports::{wifi,ssh,ssh_generation,ble,serial_start,serial_stop}` | Gateway das portas de serviço consumidas pela composição da UI. Centraliza Wi-Fi, SSH, BLE e Serial; `cyberdeck_ui.cpp` não referencia mais diretamente `wifi_mgr_*`, `ssh_client_*`, `ble_mgr_*` ou `bridge_start`. Serial expõe stop cooperativo bounded. A porta SSH também expõe a geração monotônica aceita para filtragem de eventos stale; os callbacks continuam bounded nos contratos públicos existentes; a conversão geral para event bus permanece pendente. |
| `components/cyberdeck/src/apps/shell/cyberdeck_shell_session.cpp` | `session::execute_line`, `help_text`, `expand_app_file_operand` | Resolve help na rota dinâmica antes do shell local e do passthrough SSH, preservando o eco normal do comando. `help_text` concatena os 12 comandos legados com comandos dos manifests atualmente registrados, independentemente do lifecycle; remove colisões/duplicatas e categoriza as linhas como `[terminal]`/`[app]`. Apps como `edit`/`demo` aparecem quando registrados; em safe mode, só aparecem apps registrados nesse runtime. O runtime permanece fora do formatter header-only host-linkable. REQ-REL-01..12: `expand_app_file_operand` roda só no ramo `dispatch_target::supervisor`, grava a linha reescrita em `dispatched` (usada apenas por `runtime.execute_line`) e mantém `line` como fonte de echo, `log_event`, `history_.add`, help, `cat`, shell local, `poweroff`, SSH e parser legado. Whitelist explícita (`image` sempre; `edit` só com cwd exatamente `/data`), operando relativo único (sem segundo argumento; `edit save` é subcomando reservado), sem componente vazio/`.`/`..` e resolução 100% lexical na task de UI (sem `stat`/`readlink`, symlink nunca é seguido ali). Dois ramos: cwd cujo primeiro componente é `data`/`system` resolve por `cyberdeck_vfs_namespace::resolve` e exige backend de filesystem, preservando os tetos do VFS (16 componentes/64 bytes); qualquer outro diretório real do cartão — inclusive `/`, `/imagens`, `/fotos` e `/data2` — compõe `cwd + operando` recusando metadata (`apps`/`tmp`/`dev`) e o alias físico `sdcard` no primeiro componente e aplicando a regra de componente do shell (1..255 bytes, sem `\`), sem os tetos do VFS. `install_operand` preserva prefixo e sufixo digitados e recusa a expansão quando a linha final passaria de `k_runtime_max_line_bytes` (256, espelho do limite privado do runtime) em vez de truncar; qualquer desvio é pass-through e mantém mensagem/rejeição atuais. |
| `components/cyberdeck/include/apps/shell/cyberdeck_shell_console.h`, `components/cyberdeck/src/apps/shell/cyberdeck_shell_console.cpp` | `k_terminal_limit`, `utf8_char_count`, `utf8_valid_start_offset`, `truncate_left_utf8`, `fit_prompt_marker`, `fit_visible_line`, `session_mode`, `mode_for`, `surface_state`, `line_input`, `line_view`, `compose`, `first_token`, `is_legacy_command`, `dispatcher::resolve`, `dispatcher::collisions` | Politica pura do console do shell (Fase 7), sem LVGL, ESP-IDF, terminal ou sessao local. As helpers de UTF-8 e de ajuste de largura foram movidas do TU anonimo de `cyberdeck_ui.cpp` sem alterar comportamento, de modo que prompt, linha e scrollback tem uma unica autoria sobre o limite de 12288 bytes (`k_terminal_limit = cyberdeck_edit_line::limit`). `compose` aplica mascara na senha, suprime o prompt local quando outro dono controla a entrada ou quando SSH esta conectado, preserva a linha remota filtrada sem inferir prompt e clampa o cursor na janela visivel UTF-8. `dispatcher` resolve o primeiro token e preserva o roteamento existente. |
| `components/cyberdeck/include/apps/shell/cyberdeck_shell_app.h`, `components/cyberdeck/src/apps/shell/cyberdeck_shell_app.cpp` | `cyberdeck_shell_app::application` (`get_manifest`, `init`, `start`, `stop`, `teardown`, `running`, `execute`, `attach_console`, `detach_console`, `console`, `console_ready`, `mode`, `compose_line` e a fachada nula-segura de console), `cyberdeck_shell_app::global_application` | `cyberdeck.shell` como aplicacao de primeiro plano real (Fase 7), registrada no supervisor em vez de `service_application` com hooks stub. `start` e idempotente, falha fechado sem host de composicao e cria um `cyberdeck_shell_session::session` novo por ciclo, o que isola historico, edicao, tokens Wi-Fi e buffer de passkey; `stop` e idempotente, apaga o passkey antes de liberar o console e nunca reaproveita uma sessao descartada. `detach_console` para a aplicacao e devolve o host emprestado, e `attach_console` nao cria console: quem cria e o supervisor. A fachada e nula-segura (sem console, entrada e descartada e um chunk virtual nunca reivindica Enter), e `compose_line` sincroniza o editor antes de composing. O manifesto declara `app_type::foreground`, dependencia de `cyberdeck.event_log`, recursos/capacidades, stack 8192, fila 8 e `owns_console`, sem verbo de comando porque o console e dirigido pela entrada. `execute` permanece `not_handled` para que o supervisor nunca reivindique uma linha em nome do shell. Nao inclui LVGL nem chama backends de plataforma; `start` não renderiza diretamente e deixa o primeiro prompt para o timer do contexto LVGL. |
| `tests/host/keymap/test_shell_app.cpp` + `tests/host/keymap/Makefile` | `test_shell_app` | Teste comportamental host da Fase 7 com host de sessao falso: matriz de composicao do prompt (menu, senha mascarada, SSH online sem prompt algum, entrada de outro dono que suprime o prompt por completo), helpers de UTF-8 e de modo com fallbacks, limites bounded e clamp do cursor, linha remota apenas de view (`remote_prompt_literal_contract`: ausencia de marcador fixo, de prompt remoto inferido e de prompt local no modo conectado, `text() == "pwd"` sem marcador, linha remota verbatim, cursor em codepoints sem prompt no conectado e com o prompt local no desconectado, clamp no prefixo oculto, `reserved()` igual a cauda composta sem prompt e payload/porta de senha/host key/banda do compositor sem prompt) e preservacao dos modos (`ssh_mode_preservation_contract`: senha mascarada, TOFU de host key e volta ao console local sem residuo de marcador ou prompt de senha), politica de despacho (exclusividade de `app`, legados nunca interceptados, comando declarado roteado, linha vazia/desconhecida/oversized com falha fechada, colisoes reportadas e registry cheio), manifesto e ownership do console (start/stop idempotentes, start sem host falha fechado, fachada nula-segura, console novo e isolado a cada start, dois consoles independentes, tokens Wi-Fi lidos do console possuido) e propriedade pelo supervisor (dependencia declarada ausente mantem o shell `failed` sem console, `app stop cyberdeck.shell` recusado pelo console dono, lifecycle por API ainda disponivel e `at()` bounded). |
| `tests/host/keymap/test_shell_app_contract.py` | contrato estrutural da Fase 7 | Protege as fronteiras de ownership que o binário host nao alcanca: `cyberdeck.shell` registrado pela aplicacao real (sem `start_shell`/`stop_shell`/`service_application s_shell`), manifesto com tipo/dependencia/`owns_console`, hooks de lifecycle reais, UI sem sessao propria e sem recompor marker/linha, `attach_console` antes do dispatcher de teclado, `detach_console` no teardown, ordem `app` antes da reserva legada e da lista de comandos declarados, switch legado intacto na sessao, reserva derivada do catalogo de ajuda, SSH como `session_mode` derivado de `ssh_phase()`, ausencia de LVGL/ESP-IDF na aplicacao e registro no CMake. |
| `tests/host/keymap/test_lvgl_shell_lifecycle_contract.py` | TEST-LVGL-01/02 | Contrato estrutural do handoff shell/LVGL: `start` sem render direto, primeiro prompt marcado para o timer LVGL, callback cat via `lv_async_call` com wake explícito bounded, rollback quando o agendamento falha, stop/join antes da liberação, geração consumida/incrementada e callback tardio rejeitado por `closing`/geração; teardown da UI quiesce o worker antes de desprender o console. Executar isoladamente por `make test_lvgl_shell_lifecycle_contract`. |
| `tests/host/keymap/test_app_runtime.cpp` + `tests/host/keymap/Makefile` | `test_app_runtime` | Testa registro duplicado, manifesto expandido, `app info` com API/tipo/capacidades/stack/fila/comandos, hooks explícitos `init`/`teardown`, listagem, lifecycle, dispatch, lazy-start de comandos foreground, rejeição sem auto-start para service/background, limites de estado e passthrough de comandos desconhecidos. Cobre a regressão de lifecycle descoberta no dispositivo: `slow_app`/`slow_dependent_app` provam que um hook de start que excede o orçamento mas retorna sucesso permanece `running` e não bloqueia dependentes (orçamento é diagnóstico, não estado), enquanto `failing_app`/`failing_dependent_app` confirmam que falha real continua fail-closed e nomeia a dependência ausente. Adiciona casos de validação de manifesto/registro, lifecycle, comandos, tokenização, logger e supplier; snapshot atual: 166 checks (baseline 84). O Makefile compila o teste host diretamente com a implementação real do runtime e mantém `test_app_runtime` em `BINS` e no agregado `test`. |
| `tests/host/keymap/test_runtime_sdk.cpp` + `tests/host/keymap/Makefile` | `test_runtime_sdk` | Teste host determinístico mínimo dos três TUs SDK anteriormente ausentes no guard: logger tipado com limites/rejeição de campos sensíveis, storage bounded-read fail-closed e catálogo derivado de manifestos com preservação dos comandos legados. Liga as implementações reais com `-O0 --coverage`, sem produção, hardware ou TEST-TIME. |
| `tests/host/keymap/test_os_transformation_backlog_contract.py` + `os_transformation_traceability.md` + `Makefile` | REQ/AC-SDK-01, LOG-01, CMD-01, REPLY-01, BOOT-01, DOC-01 | Contratos host-only, determinísticos e pré-implementação para `storage.bounded_read` sem VFS/handles, logger bounded sem segredos, catálogo/manifesto/dispatch preservando legados, output/SSH sem framing universal, migração declarativa parcial do boot e rastreabilidade. Os cenários não usam hardware nem fornecem implementação fake; o alvo `test_os_transformation_backlog_contract` deve permanecer RED para lacunas de implementação. |
| `tests/host/keymap/test_resource_sd_quota_contract.py` + `os_transformation_traceability.md` + `Makefile` | REQ/AC-RES-01, SD-01, QUOTA-01, GUARD-01, TRACE-01 | Contratos host-only para catálogo readonly bounded de assets compilados, pacote SD somente metadata/version/checksum de dados/assets com falha fechada, quotas bounded revogáveis, guardrails de event bus/reply universal/loader dinâmico e matriz restrita ao escopo aprovado. Sem hardware, instalação ou execução de código; o alvo é isolado e RED enquanto os contratos de produção estiverem ausentes. |
| `tests/host/keymap/test_demo_app.cpp` + `tests/host/keymap/Makefile` | `test_demo_app` | Teste host da aplicação compilada em ROM: `demo_application` (manifesto, `start`/`stop`, `running` e `execute` via `cyberdeck_apps::application`). O alvo `test_demo_app` do Makefile liga `test_demo_app.cpp` com `cyberdeck_demo_app.cpp` e `cyberdeck_app_runtime.cpp`, no mesmo padrão de `test_app_runtime`, e entra em `BINS` e no agregado `test`. `components/cyberdeck/src/apps/demo/cyberdeck_demo_app.cpp` passa a ser coberto pelo gcovr e portanto NÃO aparece na allowlist do guard. |

| `tests/host/keymap/test_window_manager.cpp` + `tests/host/keymap/Makefile` | `test_window_manager` | Teste comportamental host da Fase 8 (TEST-WM-01..07 + TEST-REG-8-BAR + TEST-REG-8-CHROME) que liga os TUs reais de produção contra o shim LVGL completo, sem stub: superficie principal por app com limite bounded de 8 e reuso de vaga, foco centralizado com no maximo um dono do input, teardown que expira handles tardios e sobrevive a `reset`, fila FIFO de 8 notificacoes com payload no limite exato e oversized fail-closed, e o adaptador como unico dono da raiz composta (system_bar 42 px + content em coluna, exatamente dois filhos do root, init idempotente, deinit que expira as capacidades). `bar_layout_scenario` cobre a regressão BUG-8-WM-BAR: `system_bar` com 42 px fixos como primeiro item da coluna, `content` sem altura explícita (`height != LV_PCT(100)` e `height == 0`, ou seja, entregue ao flex grow), ordem de composicao barra -> content, e um modelo de coluna flex que prova `content` iniciando em `bar.bottom`, sem intersecao e terminando exatamente em `root.height`; o contrafato pré-correção (content forçado a 100% da raiz) é rejeitado pelo mesmo modelo, então as checagens não são vacuosas. `bar_chrome_scenario` (TEST-REG-8-CHROME) cobre o cromo da barra: fundo preto, `border_width`/padding 0 nos quatro lados, `pad_row`/`pad_column` 0, rolagem desligada (`LV_DIR_NONE`, sem cadeia, scrollbar `OFF`), `LV_PCT(100)` x 42 com `flex_grow` 0 declarado, padding externo de 12 px preservado na raiz, `content` ainda abaixo da barra, e o TU real do header (`cyberdeck_header_view`, o mesmo que a UI anexa a `system_bar()`) ocupando a area inteira sem deslocamento interno — a titulo, relogio e celula direita nascendo na origem da linha. Um controle com qualquer inset diferente de zero rejeita o mesmo modelo, então as checagens de "cromo zero" não são vacuosas. `static_assert` fixam a API opaca: contexto default-constructible e copiavel, mas nao forjavel. O alvo do Makefile compila com `-std=c++17 -Wall -Wextra -Werror -O0 --coverage -Ishim/full`, liga também o header view e suas dependências (`WIFI_ICON_SRC`, `WIFI_INDICATOR_SRC`, `BATTERY_VIEW_SRC`), entra em `BINS` e no agregado `test`. |
| `tests/host/keymap/test_window_manager_contract.py` | contrato estrutural da Fase 8 (TEST-WM-03/05/06/07 + TEST-REG-8-BAR + TEST-REG-8-CHROME) | Fecha as fronteiras que o binario host nao alcanca: policy pura sem LVGL/ESP-IDF/FreeRTOS (includes apenas da biblioteca padrao, sem container que possa crescer, registries em `std::array` fixos e sentinela `focused_slot_ = k_max_surfaces`), `view_context` opaca (ctor de minting privado e befriended apenas ao manager, sem `slot_` publico e sem getter), guardas de limite e ausencia de handles obsoletos (`find()` com range-check e comparacao de geracao, `create()` limpando `out` antes de qualquer decisao e nunca gerando geracao zero, `remove()` exigindo teardown, `copy_text` com clamp e terminador, `notify` recusando oversized antes do indice do anel e contabilizando drop, `reset` invalidando capacidades), LVGL confinado ao adaptador (`lv_scr_act()` em um unico TU, nenhum TU de app com API de criacao/destruicao/estilo da arvore, somente headers de `include/platform/` incluem `lvgl.h`, UI nao compoe raiz), `system_bar`/`content` vindos do adaptador com a UI anexando o header uma unica vez, ordem teardown -> remocao -> limpeza da capacidade -> `deinit` na UI, a regressão de layout BUG-8-WM-BAR (`check_bar_row_layout`: raiz com `LV_LAYOUT_FLEX` + `LV_FLEX_FLOW_COLUMN` escolhidos antes de compor as áreas, barra com 42 px e `flex_grow` 0, content com `flex_grow` 1 e nenhuma altura explícita sob qualquer grafia, teclado virtual criado no root com `LV_OBJ_FLAG_IGNORE_LAYOUT` e oculto por padrão, revelado só por `lv_obj_align` e sem reestilizar `s_menu`/`s_screen`), e a API
exclusao de layout do teclado exige a grafia LVGL 9 `lv_obj_set_ignore_layout(s_keyboard, true)`
(declarada em `lv_obj.h`; `lv_obj_add_flag(..., LV_OBJ_FLAG_IGNORE_LAYOUT)` é
`LV_DEPRECATED` em 9.x) de forma incondicional, sem guarda de preprocessador que
a compilasse fora do build host; o shim `shim/full/lvgl.h` espelha
`LVGL_VERSION_MAJOR`, `lv_obj_set_ignore_layout` e `lv_obj_is_ignore_layout` para
que o harness host compile e observe a mesma garantia, e `test_display_views.cpp`
fixa a asserção comportamental do overlay (teclado no root, `ignore_layout`
verdadeiro, oculto e sem tamanho), a regressão de cromo TEST-REG-8-CHROME
(`check_bar_chrome`: fundo preto explícito com `lv_color_hex(0x000000)`,
`border_width`/`pad_all`/`pad_row`/`pad_column` 0 e nenhum padding não-zero na
barra, `disable_scrolling` exigindo `LV_DIR_NONE` + cadeia `false` + scrollbar
`OFF` sem reabilitar `lv_obj_set_scrollable`, `LV_PCT(100)` x 42 com
`flex_grow` 0, padding externo de 12 px na raiz, header real com
`lv_obj_set_size(header, lv_pct(100), 42)` e cromo próprio zero, e o shim
`shim/full/lvgl.h` registrando o cromo aplicado com sentinela de "não aplicado"
mais os read-backs `lv_obj_get_scroll_dir`, `lv_obj_get_scrollbar_mode`,
`lv_obj_get_content_width`/`height`, sem os quais toda assert de cromo zero
passaria num default), e wiring CMake/Makefile com os alvos phony, `BINS`,
agregado `test` e as TUs fora da allowlist do guard de cobertura. O alvo do
Makefile declara todos os arquivos inspecionados como pre-requisitos, incluindo
`cyberdeck_terminal_view.cpp` e `cyberdeck_header_view.cpp`. |
| `tests/host/keymap/test_system_apps_contract.py` + `tests/host/keymap/test_screenshot_lifecycle_contract.py` | contratos dos system apps e Screenshot | Confirma manifests, ordem de startup, uso do runtime global pela UI e ausência de inicialização direta dos serviços em `app_main`; verifica também callback Wi-Fi bounded, unregister sincronizado, task/fila, handshake, stop/join fail-safe e lifecycle idempotente do Screenshot. R3: `stop_screenshot` usa deadline monotonic de 1000 ms; remove bounded (`remove_ms` exato) e `screenshot_server_stop(server_ms)` dividem o mesmo saldo; só `ESP_OK` (absent incluído) autoriza o server stop, e timeout/reentrante/invalid/saldo zero retornam false retendo `running_`/server/HTTP/ctx sem reboot; NEG-SCREENSHOT-ACK-01..12 cobre remove_ms, fail/zero branches, start sem segundo listener e WiFi stop/start preservando o slot. Mutacao do stop antigo (remove unbounded + 1000 literal) falha 9 asserções. Estrutural para o caller/server; registry remove/WiFi quiesce têm harness host. tambem exige a criacao da task SSH por `xTaskCreateWithCaps(ssh_client_task, "ssh_client", 24576` (regex tolerante a whitespace/quebra de linha) e ausencia de `xTaskCreate(` cru. |
| `tests/host/keymap/test_recovery_policy.cpp` + `tests/host/keymap/test_phase10_contract.py` + `tests/host/keymap/test_boot_sequence.py` + `tests/host/keymap/phase10_traceability.md` | Fase 10 (TEST-10-01..07) | Testa a política pura de tentativa/checkpoint, três interrupções, latch/reset e erros por app; os contratos estruturais verificam o namespace NVS `cyberdeck_rec` <=15, persistência/diagnóstico, fail-closed sem erase, safe mode com serviços permitidos e o gate `boot_ready` -> `commit_ready`. A matriz REQ/AC -> TEST fica no arquivo de rastreabilidade. `test_coverage_scope_guard.py` fixa a allowlist por conjunto exato (TEST-COV-001/013, sem contagem literal), incluindo os adaptadores event-log, recovery e USB Host/UAC, sem abrir mão dos TUs host-cobertos e forbidden. |

O runtime inicial é deliberadamente compilado no firmware: não há loader ELF,
instalação dinâmica, scripts ou execução de aplicações do SD nesta fase. O SD
continua sendo armazenamento de dados e a expansão futura deve adicionar um
host de aplicação controlado, sem permitir acesso direto a LVGL ou aos serviços.

O shell local aceita `..` somente em `cd`, faz clamp na raiz virtual `/`, rejeita
traversal nos demais comandos e protege contra symlinks. A montagem física
continua em `/sdcard`, mas esse nome não é alias válido no namespace virtual. `cat` abre por
descritores confinados, com `O_NOFOLLOW`/`openat` quando disponíveis, `fstat` e
leitura do mesmo descritor; no ESP-IDF usa abertura direta do caminho confinado
compatível com o VFS FATFS (sem objetos symlink), preservando `O_NOFOLLOW` quando
exposto, e rejeita conservadoramente plataformas host sem essas garantias. `ls` e `ls -a` usam a
raiz fisica do SD sem adicionar `/.`; limites de entradas, nome e saida sao
bounded.

### Visualizador de imagens (REQ/AC-IMG-01..05, REQ/IMGF-01..08)

Aplicativo foreground isolado `cyberdeck.image_viewer` (`image <path>`), sem
estado compartilhado com editor ou player. Recorte aprovado: BMP 24-bit
`BI_RGB`, JPEG baseline `SOF0` 8-bit grayscale/YCbCr (4:4:4, 4:2:2, 4:2:0) e PNG
8-bit sem interlace tipos 0/2/3; arquivo de até 5 MiB, 1..1280 px por eixo, até 64
imagens do diretório, navegação por setas com indicador `i/N` e `Esc` de volta ao
shell. A extensão decide o decoder (conteúdo nunca é adivinhado); zoom, varredura
recursiva e upload de JPEG/PNG ficam fora.

Navegação recuperável (REQ/AC-IMGF-06..08): uma seta que chega a um arquivo
listado cujo conteúdo/formato/limite falha **não** encerra o viewer. O app limpa
o frame anterior, mantém a página publicada e o índice aceito e publica um erro
tipado no canal próprio (`take_recoverable_error`), exibido no cromo do viewer
(título = arquivo que falhou, indicador do índice, mensagem `image: <reason>`); as
setas continuam a partir desse índice e um resultado válido limpa o erro. `Esc`
fecha. A abertura inicial `image <path>` que falha mantém o baseline: mensagem no
terminal, sem superfície e retorno ao shell. O canal recuperável nunca é
confundido com o `notice` inicial (sem parse de texto) e o erro não vai para o
terminal/`/control/terminal`.

| Arquivo | Responsabilidade |
| --- | --- |
| `components/cyberdeck/include/apps/image/cyberdeck_image_bmp.h` + `src/apps/image/cyberdeck_image_bmp.cpp` | Envelope BMP puro: assinatura `BM`, `biSize >= 40`, `biPlanes == 1`, `biBitCount == 24`, `biCompression == 0`, dimensões 1..1280, `stride = ((w*3)+3) & ~3`, coerência de `bfSize`/`bfOffBits`/`biSizeImage` e limites em 64 bits; os limites (`k_max_file_bytes` 5 MiB, `k_max_dimension` 1280) vêm do módulo de formatos.
| `components/cyberdeck/include/apps/image/cyberdeck_image_formats.h` + `src/apps/image/cyberdeck_image_formats.cpp` | Fonte única dos limites do viewer (`k_max_file_bytes` 5 MiB, `k_max_dimension` 1280, `k_max_name_bytes` 128, `k_max_frame_bytes`) e da tabela de extensões: `format_from_name` (`.bmp/.jpg/.jpeg/.png`, case-insensitive, nome 5..128 bytes) devolve `image_format`; `is_bmp_name` (listagem/upload) delega a ela, então nenhuma outra TU repete a tabela. `frame_bytes` faz o produto em 64 bits e recusa 0, >1280 ou >`k_max_frame_bytes` antes de multiplicar. A extensão é autoritativa: conteúdo divergente é rejeitado, nunca "farejado". |
| `components/cyberdeck/include/apps/image/cyberdeck_image_jpeg.h` + `src/apps/image/cyberdeck_image_jpeg.cpp` | JPEG baseline: `inspect_jpeg(prefix, prefix_bytes, file_bytes, info&)` percorre SOI/segmentos/SOF0/SOS só dentro do prefixo (`k_jpeg_prefix_bytes`) e devolve status tipado (`unsupported_variant/precision/components/sampling`, `invalid_dimension`, `truncated_segment`, `missing_scan`…). `decode_jpeg` caminha os mesmos segmentos por `read_at`, aloca **um** bloco (frame RGB565 + pool do TJpgDec, `k_jpeg_pool_bytes` derivado), decodifica por MCU com cancelamento por MCU e, antes de publicar, valida o trailer: EOI obrigatório e segundo `SOS` recusado (`multiple_scans`). EXIF/ICC são ignorados (sem rotação nem color management). Pool/`JD_FORMAT`/`JD_SZBUF` são verificados por `static_assert` contra a cópia vendorizada. |
| `components/cyberdeck/include/apps/image/cyberdeck_image_png.h` + `src/apps/image/cyberdeck_image_png.cpp` | PNG 8-bit não entrelaçado tipos 0/2/3: `inspect_png` valida assinatura, IHDR (profundidade, tipo, compressão, filtro, interlace, dimensões), PLTE (tamanho/CRC) e ordem dos chunks até o primeiro IDAT, sem ler além do prefixo; `decode_png` percorre os chunks uma vez, valida o CRC de IHDR/PLTE/IDAT/IEND, infla com `tinfl` (miniz vendorizado) numa janela de 32 KiB, remonta **uma linha por vez** (filtros 0..4) e publica o frame RGB565 no fim. `tRNS` e tipos 4/6 são recusados com `unsupported_alpha`; IDAT que expande além da geometria é cortado no primeiro byte excedente (`excessive_data`). Bytes após IEND são ignorados e não processados. Scratch declarado (`png_scratch_bytes`: janela + estado do inflater + staging + 2 linhas + paleta) é independente da altura e vive no bloco alocado; o `tinfl_decompressor` (8.376 B) **nunca** fica na stack. |
| `components/cyberdeck/src/apps/image/cyberdeck_image_source.h` | Header privado dos walkers: `source` (contexto, `file_bytes`, limite do prefixo, função `read`), `read_bytes` com `read_status` (`out_of_file`/`short_prefix`/`io_error`), leitores de prefixo/descritor e big-endian 16/32. Compartilhado por `cyberdeck_image_jpeg.cpp` e `cyberdeck_image_png.cpp`; fora do include público. |
| `components/cyberdeck/src/apps/image/cyberdeck_image_decode.cpp` (+ `cyberdeck_image_decode.h`) | Dispatcher e seam de plataforma: `decode_descriptor(ops, descriptor, file_bytes, image_format, out)` aplica os gates comuns (descritor, seams, `0 < file_bytes <= k_max_file_bytes`) e roteia BMP/JPEG/PNG; o overload sem formato continua BMP-only para o chamador atual. `decode_result` carrega `state`, o motivo BMP e `reason` (texto único vindo da tabela do formato). `default_decode_ops` é o único lugar com `pread` e alocação de plataforma (PSRAM no alvo). Os três caminhos (BMP/JPEG/PNG) consultam `cancelled` **antes** de qualquer leitura/alocação (`NEG-IMGF-CANCEL-01`: pedido cancelado desde o início devolve `cancelled` com `pixels == nullptr`, zero `read_at` e zero `allocate`, coberto por `test_image_jpeg`/`test_image_png`/`test_image_decode`). O app chama o overload com o formato resolvido pela extensão do nome listado; o overload BMP-only permanece para chamadores antigos e testes de regressão. |
| `components/cyberdeck/third_party/{miniz,tjpgd}` + `components/cyberdeck/THIRD_PARTY.md` | Código de terceiros vendorizado com licença e proveniência: miniz 3.0.2 (MIT) só com inflate/CRC-32 (compilado com `MINIZ_NO_STDIO`/`MINIZ_NO_ARCHIVE_APIS`/`MINIZ_NO_DEFLATE_APIS`) e TJpgDec R0.03 (ChaN, sem restrição de uso) com `JD_FORMAT=RGB565`, `JD_USE_SCALE=0`, `JD_FASTDECODE=1`, `JD_SZBUF=1024`. `THIRD_PARTY.md` registra URL, hashes sha256 por arquivo, licença e a lista exata de alterações locais. **`miniz.c` não é compilado diretamente:** `esp32p4.rom.ld` faz `tinfl_decompress = 0x4fc000f8` (e `tinfl_decompress_mem_to_*`, `mz_adler32`, `mz_free`), atribuição que vence a definição do objeto e fazia o firmware chamar o inflater antigo da ROM com o `tinfl_decompressor` do miniz 3.0.2 — ABI incompatível que decodificava alguns PNGs e falhava outros no dispositivo (`image: PNG decode failed`). O build usa `third_party/miniz/miniz_cyberdeck.c`, que inclui `cyberdeck_miniz_names.h` antes de `miniz.c` e prefixa os símbolos (`cyberdeck_tinfl_decompress`, `cyberdeck_mz_crc32`, …); `test_image_decoders_contract.py` e `test_image_stack_frame_contract.py` (símbolo no ELF, fora da faixa 0x4fc0_xxxx) fixam o wiring. R0.03 aceita só 4:4:4/4:2:2/4:2:0; 4:1:1 é recusado com motivo tipado. |
| `tools/gen_image_fixtures.py` + `tests/host/keymap/fixtures/image/` | Gerador determinístico das fixtures (PNG montado em Python com `zlib`, JPEG via `cjpeg`/libjpeg-turbo sobre PPM em memória) e `manifest.json` com sha256, tamanho, comando e versões das ferramentas. Os testes **nunca** re-codificam: casos negativos são mutações de 1 byte ou fixtures dedicadas. |
| `tests/host/keymap/test_image_capture_orientation.cpp` | Fixa o invariante frame→captura usado no julgamento físico: um frame RGB565 decodificado é convertido por `screenshot_bmp_rgb565_to_bgr888` nas linhas do BMP 24-bit (bottom-up, `biHeight > 0`) e relido por um leitor independente conforme a especificação; linha 0 permanece topo e R/G/B não trocam. Existe porque a triagem de 2026-11-09 leu os triplos como `R,G,B` e concluiu "inversão vertical" em BMP/JPEG/PNG, quando as mesmas capturas lidas corretamente batem com o host. |
| `tests/host/keymap/test_image_{formats,jpeg,png}.cpp` + `test_image_decoders_contract.py` | Suítes focadas dos decoders: tabela de extensões/limites; JPEG (variantes aceitas com oráculo de quadrante e tolerância declarada, restart/EXIF/APP1 grande/trailing idênticos ao frame simples, recusas tipadas, memória/cancelamento/read-fail e fuzz determinístico sob ASan+UBSan); PNG (pixels exatos por tipo, filtros 0..4, multi-IDAT/auxiliares, 1280x1280, recusas tipadas, trailing após IEND, seams e fuzz); contrato estrutural de pureza (sem LVGL/ESP-IDF/lib externa), proveniência/hashes do vendor, wiring CMake/Makefile e manifest das fixtures. | `convert_bgr_row_to_rgb565` produz o layout RGB565 do LVGL (vermelho alto, azul baixo). |
| `components/cyberdeck/include/apps/image/cyberdeck_image_fit.h` + `src/apps/image/cyberdeck_image_fit.cpp` | `fit_to_area()` inteiro e puro: escala `min(area/img)` com clamp `<= 1.0` (nunca amplia), retângulo encaixado, zoom LVGL (256 = 1:1) e posição do objeto de tamanho natural cujo centro coincide com o do retângulo — é isso que faz `lv_image_set_scale()` desenhar dentro da área. Área/imagem zero retorna `valid = false`. |
| `components/cyberdeck/include/apps/image/cyberdeck_image_decode.h` + `src/apps/image/cyberdeck_image_decode.cpp` | Decodificação streaming por descritor: lê 54 bytes de envelope e uma linha BGR por `pread`, convertendo para RGB565 no buffer final. Não existe buffer de 5 MiB: a única alocação grande é `w*h*2` (≤ 3.276.800 B) somada a uma linha de scratch no mesmo bloco, com `heap_caps_malloc(SPIRAM)` e fallback interno no alvo. `read_at`/`allocate`/`deallocate`/`cancelled` são costuras injetáveis (falha de alocação, leitura curta e cancelamento). |
| `components/cyberdeck/include/apps/image/cyberdeck_image_list.h` + `src/apps/image/cyberdeck_image_list.cpp` | Listagem determinística de até 64 imagens reconhecidas (`.bmp/.jpg/.jpeg/.png`, case-insensitive, via `is_viewer_name`/`format_from_name`) do diretório, ordenada por bytes, com marcador `truncated`; `listing_ops` usa `cyberdeck_local_shell_opendir`/`open_readonly` (raiz virtual `/`, sem `/sdcard`), então caminho confinado, symlink e arquivo > 5 MiB são recusados pelo seam real. Também expõe `valid_directory_path`, `split_image_path`, `format_position` (`i/N`, `i/N+`, `0/0`), `step_image_index` (clamp, sem wrap) e `classify_image_key` (posse de teclado enquanto a superfície existe, com ou sem frame). O parâmetro opcional `requested` (pin) promove o arquivo aberto explicitamente quando ele ordena depois da janela das 64: a página passa a ser os 63 menores + o pedido, com `count` inalterado, `truncated` verdadeiro, índice `<cap>-1` e sem duplicata; o pin só entra se o próprio scan provar que é uma imagem elegível (extensão reconhecida, nome ≤ 128, arquivo regular, não vazio, ≤ 5 MiB, sem symlink), então não contorna confinamento nem limites; `is_bmp_name` permanece apenas como predicado do upload HTTP. Nome já presente na janela não altera nada, e cancelamento/erro limpam a página. O índice e o `+` descrevem a **posição na janela**, não a posição no diretório. |
| `components/cyberdeck/include/apps/image/cyberdeck_image_list.h` (`directory_workspace`) | Staging heap-backed da página de diretório: a `image_directory` mede 8.272 B, então o worker **nunca** a coloca na stack da task `image_load` (6144 B). `run_job()` recebe a página por ponteiro e `list_images()` preenche a página do chamador em vez de criar uma cópia local. A alocação usa os mesmos hooks do decoder (PSRAM no alvo), o `release()` é idempotente e roda no destrutor, cobrindo todos os caminhos de falha. A página é criada com placement **default-init** `new (memory) image_directory;` (sem chaves), que inicia o lifetime sem o temporário de value-init de 8 KiB (**BUG-IMG-02**, frame de 9.040 B em `run_job` numa task de 6.144 B), seguida de `image_directory::clear()` in-place; `release()` encerra o lifetime com `~image_directory()` explícito (hoje trivial, garantido por `static_assert(std::is_trivially_destructible)`). Produção nunca usa a forma `image_directory{}`. Regressão em `test_image_list` (`test_directory_workspace_is_heap_backed`) e em `test_image_stack_frame_contract.py`, que mede frames reais: `-fstack-usage` do TU de listagem (corrente de 368 B) e desmontagem do `build/cyberdeck5.elf` para `run_job`/`worker_entry`/`publish`/`fail`/`start`/`stop`, comparados com `k_worker_stack_bytes` (fonte única em `cyberdeck_image_types.h`), com fail-closed se o ELF estiver mais antigo que as fontes. |
| `components/cyberdeck/include/apps/image/cyberdeck_image_worker_state.h` + `src/apps/image/cyberdeck_image_worker_state.cpp` | Protocolo puro de handoff entre a task LVGL (`enqueue`) e o worker de decode (`next`/`mark_alive`), sempre chamado com o mutex da fila retido. O worker é **persistente** (criado uma vez no `start()`, sai só por cancelamento) e `next()` aposenta `alive()`/`pending()` no mesmo passo, então um pedido que chegue na transição terminal é instruído a criar task em vez de ficar órfão em `loading`. Host-testado por `test_image_worker_state.cpp`. |
| `components/cyberdeck/include/apps/image/cyberdeck_image_navigation.h` + `src/apps/image/cyberdeck_image_navigation.cpp` | Modelo puro e compartilhado da navegação recuperável (C8/C9): `completion_disposition_for(origem, ok/failed/cancelled, current)` devolve `publish`/`recoverable_error`/`initial_error`/`discard` (cancelado ou geração superada sempre descarta); `viewer_chrome` carrega nome limitado a `k_max_name_bytes`, índice/contagem/truncado, flag de frame e mensagem; `chrome_after_publish`, `chrome_after_error` e `chrome_after_accept` aplicam cromo completo (a mensagem não tem LF; o canal de terminal acrescenta). `navigation_target` leva nome/índice/contagem/truncado do pedido aceito (D11). A produção (`application::disposition`) chama a mesma função, e o chrome é aplicado pela view/UI; `test_image_navigation` executa o modelo. |
| `components/cyberdeck/include/apps/image/cyberdeck_image_types.h` | `viewer_state` e `published_image` (frame + índice/contagem/nome), sem FreeRTOS/LVGL, compartilhados pela aplicação e pela view. |
| `components/cyberdeck/include/apps/image/cyberdeck_image_app.h` + `src/apps/image/cyberdeck_image_app.cpp` | Aplicação foreground multiformato: `execute()` valida o caminho com `format_from_name` (extensão reconhecida: `.bmp/.jpg/.jpeg/.png`; `invalid path` sem I/O), `run_job()` resolve o formato do nome listado, passa-o para `decode_descriptor`, compõe toda falha a partir de `result.reason` (fonte única por formato). Arquivo de 0 byte é **inelegível** (o seam de listagem e `open_readonly_stream` rejeitam `st_size <= 0`), então não há branch/mensagem dedicada: com outras imagens na pasta a abertura explícita responde `image: not found in directory` e, numa pasta só com o vazio, `image: no supported image in directory` (regressão em `test_image_list::test_empty_files_are_not_listed`); extensão e conteúdo divergentes falham fechado. Manifesto (`resources = display/input/storage`, `commands = {"image"}`, `owns_console = false`, `commands_require_active_foreground = false` porque `image <path>` carrega argumento, versão `1.0.4`, descrição/help citando os três formatos), fila de um job por vez com geração monotônica (resultado obsoleto descartado), task `image_load` de 6144 B criada uma única vez no `start()` (worker persistente acordado por semáforo), cancelamento cooperativo + join limitado a 200 ms no `stop()` (nunca libera memória enquanto o worker pode estar usando), publicação em slot único com mutex, `navigate(direction, target*)` reutilizando a listagem publicada (atualiza `current_index_` no pedido aceito, D11) e mensagens de erro tipadas. Owner SD (NEG-OWNER-IMG-01/02): `run_job()` adquire `cyberdeck_sd_io::acquire_global(access::read)` **antes** de qualquer `list_images`/`open_readonly_stream`/decode e mantém a lease até o último DIR/FD ser fechado e a publicação terminar (RAII, sem release antecipado); gate fechando/CLOSED recusa sem nenhum I/O de path, marca `cancel_` e encerra o job sem `fail`/publish. Novo hook interno `application::quiesce()` (não exposto a shell/UI) delega ao `stop()` bounded de 200 ms para o handoff: em timeout retorna `false` mantendo todos os recursos e nunca faz `vTaskDelete` forçado; o orquestrador só pode conceder grant após a quiescência verificada. Fechamento incerto (close(2) do FD falhou) marca `s_image_owner_unsafe` **sticky por boot** (ninguém limpa; só reboot), libera os pixels decodificados, mantém a saída de erro normal e **não publica**; `quiesce()` retorna `false` mesmo com o worker já unido enquanto o flag estiver setado, e o close não é repetido às cegas. A listagem também tem canal explícito de incerteza: `listing_ops.probe_regular_file` devolve `-1` quando o `close()` do probe falha, `close_directory` com retorno != 0 também é incerto, e `listing_ops.uncertain_close` é invocado (produção: `shell_probe_regular_file` no default e o app mapeando para o mesmo sticky) **antes** de `list_images` limpar a página e retornar `false`; open/tipo "não é regular" continuam sendo skip normal. O app configura o canal no scan enquanto a lease READ ainda está retida, então o flag é setado antes de qualquer release. A abertura explícita passa o nome pedido como pin da listagem; a abertura real refaz `open_readonly_stream` depois do scan, então arquivo removido nesse intervalo falha fechado (`image: cannot open file`) sem publicar frame ou indicador. Toda conclusão passa por `disposition()` (C8): falha em job `by_index` vira `fail_recoverable` (libera o frame anterior, preserva `directory_`/`directory_path_`/`current_index_` e publica `viewer_chrome` em `take_recoverable_error`, sem `notice_`), enquanto falha na abertura inicial vira `fail_initial` (limpa página/frame, escreve `notice_` com LF e leva ao shell). `publish()` e um pedido **aceito pelo `worker_.enqueue()`** limpam o erro recuperável pendente (se o handoff rejeita por não haver worker vivo, erro/cromo são preservados); `stop()`/`start()` zeram o canal. Nenhuma chamada LVGL no worker e nenhum I/O no caminho da UI. |
| `components/cyberdeck/include/platform/display/cyberdeck_image_view.h` + `src/platform/display/cyberdeck_image_view.cpp` | Superfície LVGL (título, indicador, rodapé, label de erro e `lv_image`) sobre `s_menu` (portanto abaixo do header de 42 px). É a **única dona** do frame exibido: `set_image()` move a posse, repointa o `lv_image_dsc_t` (magic, `LV_COLOR_FORMAT_RGB565`, `stride = w*2`, `data_size`), limpa o erro e libera o frame anterior; `apply_chrome(chrome)` aplica frame/erro + nome + indicador em um passo, e no erro (`frame == false`) chama `drop_frame()`, que repointa `lv_image_set_src(nullptr)` **antes** de liberar o frame (NEG-IMGF-RNAV-05), mantém a superfície (logo a posse das setas) e mostra a mensagem no label da área de conteúdo; um frame novo limpa o erro. `destroy()` repointa/libera o último frame e destrói a árvore. Cromo do tema zerado no bitmap e layout recalculado em `LV_EVENT_SIZE_CHANGED`; acessores `status()`, `position_text()`, `error_text()`, `has_error()`, `has_image()` e `exists()` expõem o estado para o teste. |
| `components/cyberdeck/src/platform/display/cyberdeck_ui.cpp` | Integração: `s_image_view`, `s_image_chrome` (estado aplicado), `s_image_status_timer` (100 ms), `process_image_status` (instala frames; consome `take_recoverable_error` aplicando o cromo do viewer **sem** `switch_foreground`/`append_output`; consome `take_notice` do erro inicial via `abandon_image_view`, que escreve no terminal e volta ao shell), `image_navigate`/`image_local_key` (aplica `chrome_after_accept` na hora e passa `s_image_view.exists()` — não `has_image()` — para `classify_image_key`, então o erro recuperável mantém as setas), gate `image_view_active()` no teclado físico, `terminal_key` e `terminal_insert`, e destroy no teardown junto do timer. |
| `components/cyberdeck/include/apps/runtime/cyberdeck_app_runtime.h`, `cyberdeck_app_quota.h` | Capacidade do registry elevada para 21 nos dois headers independentes, com `static_assert` de igualdade (registro excedente aborta o boot). |
| `tests/host/keymap/test_image_bmp.cpp`, `test_image_fit.cpp`, `test_image_formats.cpp`, `test_image_jpeg.cpp`, `test_image_png.cpp`, `test_image_decode.cpp`, `test_image_list.cpp`, `test_image_navigation.cpp`, `test_image_view.cpp`, `test_image_capture_orientation.cpp`, `test_image_stack_frame_contract.py`, `test_image_decoders_contract.py`, `test_image_viewer_contract.py` | Testes focados; ver matriz abaixo. |
| `tests/manual/image-viewer-validation.pt-BR.md` | Roteiro físico A..F (limites, proporção, navegação por setas, lifecycle, manifesto/help, multiformato e navegação recuperável F21..F27). |

#### Matriz REQ/AC -> TEST (imagem)

| REQ/AC | Cobertura host |
| --- | --- |
| REQ/AC-IMG-01 (caminho confinado, BMP 24-bit BI_RGB, limites, falha fechada) | `TEST-IMG-PATH-01..05` (inalterados) + `TEST-IMG-PATH-06..08` (promoção do pedido com bytes reais decodificados, TOCTOU removido entre scan e abertura, e inelegibilidade/limites do pin: png, diretório `x.bmp`, vazio, >5 MiB, symlink, nome 129 e nome de exatamente 128), `TEST-IMG-BMP-01..06`, `TEST-IMG-LIMIT-01..04`, `TEST-IMG-FAIL-01..03` em `test_image_list` e `test_image_decode`; `test_image_bmp` fixa envelope, stride com padding, ordem de linha e teto derivado das constantes. |
| REQ/AC-IMG-02 (exibição completa, proporção preservada) | `TEST-IMG-FIT-01..04` em `test_image_fit`; `TEST-IMG-VIEW-01..03` em `test_image_view` (colocação dentro da área, resize, escala sem recriar, cromo zero). |
| REQ/AC-IMG-03 (navegação 1..64, indicador, clamp) | `TEST-IMG-NAV-01..09` (inalterados; NAV-05 vale para a listagem sem pin) + `TEST-IMG-NAV-10..13` em `test_image_list`: forma exata da página promovida (64+1 e 78, `<cap>/<cap>+`, extremos `1/<cap>+`), não perturbação quando o pedido já está na janela (rank 10 e rank `cap`), bordas de capacidade (`== cap` sem `+`, `< cap`), invariante de retenção com 2×cap e rank 90 (vítima = último ordenado, não o primeiro), enumeração reversa e repetição determinísticas, cancelamento/falha com página promovida semeada (limpa, sem página parcial) e clamp das setas dentro da janela. |
| REQ/AC-IMG-04 (lifecycle, isolamento, troca rápida) | `TEST-IMG-LIFE-02..04` em `test_image_view` (liberação do frame anterior, destroy idempotente, sem crescimento de filhos); `TEST-IMG-LIFE-05/06` em `test_image_worker_state` (sweep exaustivo de interleavings request/take provando que nenhum job fica órfão na transição do worker, incluindo o caso que travava em `loading`) e em `test_image_list` (cancelamento cooperativo da varredura: aborta no primeiro poll ou após N entradas sem publicar página parcial); `TEST-IMG-LIFE-10` estrutural no contrato (um único `xTaskCreate`, zero no `request()`, worker decide sob mutex). `TEST-IMG-LIFE-07` (SD indisponível) permanece no roteiro físico. |
| REQ/AC-IMG-05 (manifesto, 21 apps, help) | `test_image_viewer_contract.py` (manifesto posicional, igualdade das capacidades, registro em `k_apps`, lista de diagnóstico, CMake, wiring do Makefile, versionamento) + `test_shell_help` / `test_shell_help_contract` (`image [app]`, `image help`, inventário de 21, `TEST-IMG-HELP-01..03`). |
| REQ-IMGF-01..05 / AC-IMGF-01..06 (decoders puros JPEG/PNG, dispatch, limites, memória e cancelamento; listagem/app/help multiformato) | `test_image_formats` (tabela única + limites derivados), `test_image_jpeg` (TEST-IMGF-JPG-01..11, NEG-IMGF-JPG-01..15), `test_image_png` (TEST-IMGF-PNG-01..10, NEG-IMGF-PNG-01..22 + trailing após IEND), `test_image_decoders_contract.py` (C1..C7 estruturais: pureza das TUs, proveniência do vendor, wiring CMake/Makefile, manifest das fixtures). A matriz e os deltas de spec vigentes ficam em `docs/agent-state/image-formats/tester.md` (última extensão decide o formato; bytes após `IEND` ignorados sem interpretar; `IEND` ausente falha; JPEG 4:1:1 recusado como `NEG-IMGF-JPG-16`). O upload HTTP permanece BMP-only (`validate_upload_name`), coberto por `test_control_upload_protocol`. |
| REQ-IMGF-06..08 / AC-IMGF-07..10 (navegação recuperável, canais tipados, posse de teclado, geração/stale) | `test_image_navigation` executa C8/C9 (matriz origem×ok/failed/cancelled×current, cromo de publicar/erro/aceite, setas rápidas e cancelamento), `test_image_view` cobre C10 (erro sem frame, liberação do frame anterior 1×, limpeza no sucesso/destroy sob ASan+UBSan) e `test_image_list` cobre TEST-IMGF-RNAV-14/NEG-IMGF-RNAV-15 (posse das setas segue a superfície, não o bitmap). `test_image_viewer_contract.py` fixa C11/C12/C13: canal `take_recoverable_error` one-shot separado de `notice_`, página/índice preservados em `fail_recoverable`, `navigate()` sem rescan, ramo recuperável da UI sem `switch_foreground`/`append_output`, ramo inicial com os dois, comparação de geração em `disposition()`/`fail_initial()` (com `cancel_`) e cancelamento sem diagnóstico. Roteiro físico F21..F27 cobre as setas reais. |

Limites declarados: `test_image_view` roda sob o shim LVGL com ASan+UBSan, mas a
escala RGB565 no painel real, o consumo de PSRAM durante uma troca de imagem e a
navegação por setas físicas (não injetáveis pela ponte serial) continuam itens
do roteiro manual no Tab5. **BUG-IMG-01** (reboot ao abrir BMP por `image_directory` de 8.272 B na
stack de 6144 B do worker) foi corrigido com staging no heap; **BUG-IMG-02** (o temporário de
value-initialization do mesmo agregado mantinha o frame em 9.040 B) foi corrigido com placement
default-init + `clear()` (lifetime C++17 correto), e `release()` encerra o lifetime explicitamente. Ambos têm regressão que mede frames reais; a nova tentativa física continua
pendente. O worker/FreeRTOS não é linkável no host: sua
sincronização é provada pelo modelo puro `worker_state` e por contrato
estrutural, não por execução concorrente real. O orçamento de 200 ms do `stop()`
cobre apenas uma parada de filesystem de dispositivo, que não é cancelável; se
estourar, nada é liberado (sem UAF) e o `stop()` falha — um `start()` posterior
recusa enquanto o worker antigo não for colhido. A navegação recuperável
(REQ-IMGF-06..08) é provada no host pelo modelo puro + view sob shim + contrato
estrutural; as setas físicas não são injetáveis pela ponte, então o aceite do
comportamento na tela (frame anterior some, erro tipado aparece, seta seguinte
funciona, `Esc` fecha) depende do roteiro manual F21..F27 num build/flash
autorizado. O `Quality Gate` formata integralmente os headers/fontes/TUs de teste
do viewer (incluindo formats/jpeg/png/navigation/capture_orientation) e roda
cppcheck nos decoders novos; `third_party/` vendorizado fica fora por política e
os contratos Python entram pelo agregado `test` (detalhes na linha do workflow,
seção de CI). O agregado host roda após o build do firmware; o PATH do host é
montado primeiro e os bin dirs RISC-V entram depois, porque o stack contract
exige o ELF/nm e o `as` cruzado não pode sombrear o binutils host. A descoberta
trata `idf_tools.py export` como sondagem tolerante (status/stderr diagnósticos,
sem abortar) e cai para `$IDF_TOOLS_PATH/tools`, `~/.espressif/tools` e
`command -v`, sempre com guards fail-closed.

### SSH

Recorte da Etapa 4: `cyberdeck_service_ports::ssh_disconnect_and_wait` e a
porta usada pelo teardown da UI antes da destruicao de `s_ssh_event_queue`.
Callbacks SSH mantem payload bounded ao maior chunk do transporte (1023 bytes,
pois o cliente SSH le ate 1023 bytes por vez); chunks acima desse contrato
sao descartados sem copia e avancam o epoch de ressincronizacao. Dados
descartados por overflow sao contados em contador saturante. Eventos de estado removem dados antigos para
reservar espaco quando necessario; quando a fila cheia contem apenas estados,
o novo estado e descartado e contabilizado separadamente para diagnostico.

| Arquivo | Simbolos/contrato | Papel |
| --- | --- | --- |
| `components/cyberdeck/src/apps/ssh/ssh_client.cpp` | `ssh_client_connect`, `ssh_client_generation`, `ssh_client_send_data`, `ssh_client_disconnect`, `ssh_client_disconnect_and_wait` | Cliente libssh assincrono, task FreeRTOS, PTY, senha, host key e callbacks de estado/dados; cada conexão aceita recebe geração monotônica `uint64_t`, publicada pela task/callback; callbacks não tocam LVGL nem adquirem `bsp_display_lock`; teardown cooperativo com espera bounded via `vTaskDelay` ate `s_task_handle` ficar nulo. A task e criada com `xTaskCreateWithCaps(ssh_client_task, "ssh_client", 24576, ..., 5, &task, MALLOC_CAP_SPIRAM)`, portanto o TCB permanece interno e a stack de 24576 bytes vem da PSRAM (a heap interna não comporta a stack); o par de APIs é obrigatório e todos os 12 pontos de autoexclusão usam `vTaskDeleteWithCaps(NULL)` para liberar a stack externa, sob pena de vazar memória da PSRAM. `ssh_client_connect` registra `ESP_LOGE` e devolve `ESP_FAIL` se a criação falhar, mantendo `s_task_handle` nulo. Eventos de sessão sao publicados pela API leve do Wi-Fi e consumidos pela `net_worker`; o cliente nao inclui nem chama o backend Wi-Fi diretamente e nao remonta o storage. |
| `components/cyberdeck/include/apps/ssh/ssh_client.h` | `ssh_client_generation_t`, `ssh_client_state_t` e API SSH | Contrato entre UI e cliente, incluindo callbacks com geração, consulta da geração e a API de desconexao com espera bounded. |
| `tests/host/keymap/test_ssh_task_alloc_contract.py` | TEST-SSH-001/002/003/008 | Contrato estrutural host da alocacao da task SSH (nao linkavel no host por acoplar libssh/FreeRTOS): exige `xTaskCreateWithCaps(..., MALLOC_CAP_SPIRAM)` com 24576 e ausencia de `xTaskCreate(` cru, exatamente 12 `vTaskDeleteWithCaps(NULL)` e nenhum `vTaskDelete(NULL)`, ramo de falha com `ESP_LOGE`/`s_task_handle` nulo/give unico do mutex/`ESP_FAIL`, e documentacao da stack externa no `code-map.md`; as comparacoes de chamada usam visao normalizada (whitespace/quebra de linha colapsados), entao nao acoplam ao layout do formatador sem perder forca; executado no alvo agregado `make test`. Cobertura de runtime real (alocacao sob heap interna fragmentada, ausencia de leak e conexao) permanece validacao de hardware via ponte Serial-JTAG (TEST-SSH-004/005/006). |
| `components/cyberdeck/src/apps/shell/cyberdeck_terminal_filter.cpp` + `tests/host/keymap/test_terminal_filter.cpp` | classe/funcoes do filtro incremental | Remove ANSI/CSI/OSC, normaliza CR/LF, descarta C0/DEL e preserva UTF-8; o teste host cobre fragmentacao, particionamento e bytes UTF-8. `test_remote_prompt_is_preserved_literally` fixa que o prompt remoto e a unica fonte de prompt: variantes de prompt, prompt sob ANSI, UTF-8 e a antiga grafia `ssh> ` sao preservados byte a byte, CR/CRLF viram um unico LF e o filtro nunca acrescenta quebra que nao veio; `test_remote_prompt_survives_partition_invariance` fixa o mesmo texto em qualquer fatiamento, inclusive na fronteira ANSI/prompt, dentro do CRLF e com CR isolado no flush (flush idempotente). A UI propaga um epoch monotônico de descarte dos eventos SSH (incluindo payload acima do contrato de transporte) até o próximo evento da mesma geração e ressincroniza o filtro descartando somente sua cauda ANSI incerta, sem reconstruir bytes. Após gap explícito, `resync_after_gap()` descarta somente uma cauda plausível `[0-9;]*m`, com orçamento de 16 bytes de parâmetro (`k_gap_parameter_limit`); o primeiro byte fora desse padrão é reprocessado como texto, evitando consumo indefinido. `test_gap_resync_discards_only_the_bounded_ansi_tail` fixa esse contrato (cauda com e sem terminador, orçamento e sua fronteira, byte incompatível reprocessado, gaps repetidos, `flush` desarmando e CR antes/depois do gap). |
| `components/cyberdeck/src/apps/shell/cyberdeck_ssh_line_composer.cpp` + `tests/host/keymap/test_ssh_line_composer.cpp` | `cyberdeck_ssh_line_composer` | Mantem no maximo um comando pendente e suprime somente o eco byte a byte do payload. `test_remote_prompt_is_preserved_by_composer` fixa que o compositor nao conhece nenhum prompt: um prompt remoto diverge do payload em k == 0 e e preservado integralmente, tanto na grafia tipica quanto na antiga grafia `ssh> `, tambem fragmentado byte a byte; um comando cujo prefixo coincide com o prompt continua com eco suprimido. Saida remota e LF recebido sao preservados verbatim; o compositor e `get_rendered_output()` nao fabricam LF nem separador. |

| `tests/host/keymap/test_terminal_output_contract.py` | T-COAL-01/02, T-BOUND-01/02, T-CTX-01/02, T-FLUSH-01/02, T-FILTER-01, T-REG-01, T-REG-02, T-REG-03, T-GAP-01/02/03/04 | Contrato estrutural host da UI nao linkavel: verifica coalescencia por dirty/timer, limite 12288 e poda UTF-8-safe, contexto LVGL sem lock reentrante, flush imediato, ordem filtro/compositor e preservacao da edicao. T-COAL tambem fixa o payload do evento SSH de forma **relacional ao transporte**: `k_ssh_event_data_limit` tem de ser igual a `sizeof(rx_buffer) - 1`, derivado de `ssh_client.cpp` (nunca um literal arbitrario como o antigo 256, que truncaria silenciosamente todo chunk cheio legitimo); o elemento do evento so pode dimensionar arrays pelas constantes nomeadas; e a rejeicao fail-closed de payload acima do contrato tem de ocorrer antes de qualquer `memcpy`, sem `static_cast` de truncamento e sem carimbar epoch em um evento que nao existe. T-REG-02 fixa a ausencia de marcador fixo e de inferencia: `k_ssh_marker` e a grafia `ssh> ` estao ausentes do header, do TU do console, da UI, da sessao, do filtro e do compositor, o console so sintetiza os dois prompts legitimos, e `state.ssh_connected` decide a `visible_line` e suprime o prompt local com `else if (!state.ssh_connected && !state.input_owned_elsewhere)` (e exige os cenarios `test_remote_prompt_is_preserved_literally`, `test_remote_prompt_survives_partition_invariance` e `test_remote_prompt_is_preserved_by_composer`); T-REG-03 fixa que o scrollback e aparado por `view.reserved()` e que o LF visual e unico, condicional a saida normalizada nao terminar em LF, orcado em `available - 1` e nunca escrito de volta no scrollback retido; tambem exige os cenarios comportamentais `test_prompt_matrix_executes_production_composition` e `test_visual_separator_executes_production_statements`; T-GAP-01/02/03 fixa o seam de gap (campo `discard_epoch` no elemento da fila, `s_ssh_discard_epoch`/`s_ssh_applied_discard_epoch`, os tres sítios de descarte de dados e os dois de estado passando por `mark_ssh_event_discarded`, payload acima do contrato de transporte rejeitado em fail-closed antes da copia, evicção re-selada com o epoch do descarte, filtro de geração stale **antes** da guarda de epoch, `reset_ssh_output_filter()` chamada uma unica vez e sem tocar o compositor, e o sync do epoch apenas em `ssh_connect` com `ESP_OK`), exige a ausencia de `0x9B`/`0x9D` no filtro e a presenca dos cenarios de `test_terminal_filter.cpp` e de `test_ssh_output_gap.py`; T-GAP-04 exige `s_ssh_output_filter.resync_after_gap()` exatamente uma vez e depois da guarda de epoch no filtro incremental (o reset sozinho devolveria `34m` para a tela), mais o contrato do header (`void resync_after_gap();`, `k_gap_parameter_limit = 16`, o limiar no `.cpp`) — os quatro cenarios e as duas dimensoes do header tambem ficam listados por nome, logo nao podem ser removidos em silencio; executado isoladamente e no alvo agregado `make test`. |
| `tests/host/keymap/test_ssh_output_gap.py` + `tests/host/keymap/Makefile` | `test_ssh_output_gap` | Harness comportamental host do seam de gap da saida SSH (REQ-01/02/03/04). A UI nao e linkavel, entao o harness extrai *verbatim* da `cyberdeck_ui.cpp` o `enum`/`struct` do evento, as tres constantes, os dez globals, os nove corpos (`append_output`, `reset_ssh_output_filter`, `mark_ssh_event_discarded`, `current_ssh_discard_epoch`, `discard_ssh_line_composer`, `process_ssh_data`, `on_ssh_data`, `on_ssh_state`, `process_ssh_events`) e o bloco `if (result == ESP_OK)` de `shell_session_host::ssh_connect`, compilando-os contra os TUs reais `cyberdeck_terminal_filter.cpp`, `cyberdeck_ssh_line_composer.cpp`, `cyberdeck_shell_console.cpp` e `cyberdeck_app_runtime.cpp`. Apenas a fila bounded (FIFO, capacidade de producao, `pdFALSE` em overflow/underflow) e os efeitos de LVGL (`render_terminal`, a linha de status de `process_ssh_state`) sao duplos do harness, no mesmo padrao do host falso de `test_shell_session.cpp`. Cobre: prompt `ESC[01;34m~$ ESC[00m` sem perda em todos os fatiamentos; gap sinalizado antes de `34m~$ ` sem vazamento de ESC nem replay; guarda aplicada uma vez por avanco de epoch; evicção por evento de estado; fila so de estados com contadores separados; geração stale descartada antes da guarda; limite de payload derivado do transporte e rejeicao fail-closed do chunk acima dele (TEST-SSH-02/03); scrollback de 12288 sob chunks de transporte cheios (TEST-SSH-04); sync do epoch no connect (TEST-SSH-05); e invariantes de payload/eco com o reset do gap tocando apenas o filtro ANSI. O limite nao e literal: `transport_chunk_limit()` deriva `sizeof(rx_buffer) - 1` de `ssh_client.cpp` e um `static_assert` compila a relacao no harness, de modo que reduzir o slot ou mover o buffer de recepcao sem mover o outro lado falha o build do teste. |

O parser de alvo suporta IPv4, IPv6 entre brackets, usuario e porta. A selecao
de familia usa `inet_pton`; hostnames continuam usando `ANY`. O overlay local de
`sock_utils` fornece `getnameinfo` dual-stack e flags compativeis com libssh/lwIP.

Com SSH conectado, a view da linha nao fabrica marcador nem tenta classificar ou
detectar o prompt remoto. A saida recebida continua passando pelo filtro e pelo
compositor existentes, preservando seus bytes normalizados; a UI e
`get_rendered_output()` nao acrescentam LF entre a saida e a linha
editada. O cursor e `reserved()` continuam
relativos apenas ao texto efetivamente visivel, e payload, echo, protocolo e
estados SSH permanecem inalterados. O compositor SSH preserva a saida remota e
LF recebido verbatim, sem inserir LF ao resolver eco, divergencia ou
desconexao.

Rastreabilidade da composicao visual (host, sem hardware):

| REQ/AC | TEST | Evidencia |
| --- | --- | --- |
| REQ-1/AC-1 prompt remoto literal, sem marcador fixo nem inferencia | `test_prompt_behavior.py` (`test_prompt_matrix_executes_production_composition`) | Harness compila o TU real `cyberdeck_shell_console.cpp`; varredura exaustiva de 8 superficies (`ssh_connected`/`password_pending`/`input_owned_elsewhere`) x 4 `cwd`s afirma que `marker` so pode ser `""`, `"Password: "` ou terminar em `"$ "`, nunca conter `ssh> `, `ssh`, `root@` ou `@host`; conectado devolve `marker == ""` e a entrada editada sem marcador local; `visible_line`/`fitted_line` verbatim |
| REQ-1/AC-1 (fronteira nao linkavel) | `local_prompt_contract.py`, `test_terminal_output_contract.py` | `k_ssh_marker` ausente do header e do TU do console; literais `ssh> `, `root@`, `%h`, `%n`, `@%` ausentes; exatamente 2 pontos de atribuicao (`view.marker =`); `state.ssh_connected` aparece duas vezes, no ternario de `visible_line` e na guarda que suprime o prompt local (`else if (!state.ssh_connected && !state.input_owned_elsewhere)`); `ssh>` ausente na UI, na sessao, no filtro e no compositor |
| REQ-1/AC-1 (prompt remoto pelo fluxo remoto) | `test_terminal_filter.cpp` (`test_remote_prompt_is_preserved_literally`) | Prompt tipico, variantes (`root@host:/etc#`, `[user@host ~]$`, `bash-5.2$`), prompt sob ANSI reduzido aos seus bytes, UTF-8 (`usuário@host:~$ café`) e a antiga grafia `ssh> ` treated como texto remoto ordinario, tudo preservado byte a byte |
| REQ-1/AC-1 (fragmentacao) | `test_terminal_filter.cpp` (`test_remote_prompt_survives_partition_invariance`), `test_ssh_line_composer.cpp` (`test_remote_prompt_is_preserved_by_composer`) | Prompt remoto fatiado de 1 a `raw.size()` bytes produz sempre o mesmo texto; corte na fronteira ANSI/prompt e dentro do CRLF; no compositor, prompt remoto diverge do payload em `k == 0`, e preservado sem LF fabricado e nao e engolido pela regra de eco; comando cujo prefixo coincide com o prompt continua com eco suprimido |
| REQ-SSH-02/AC-2 saida remota e LF preservados | `test_prompt_behavior.py` (`test_visual_separator_executes_production_statements`) | `get_rendered_output()` preserva a saida recebida e nao fabrica LF; saida ausente ou ja terminada em LF nao recebe byte adicional, e saida sem LF permanece sem LF. `available == 0` nao escreve nada; a matriz tambem cobre a cauda conectada (`ssh_connected`, sem prompt), onde `reserved()` desconta zero byte |
| REQ-2/AC-2 (CR/CRLF normalizados decidem a regra) | `test_prompt_behavior.py`, `test_terminal_filter.cpp` | `root@host:~$ ls\r\n` e `root@host:~$ ls\r` normalizam em um unico LF e a regra visual nao acrescenta nada; `\r` isolado no fim so vira LF no `flush()`, que e idempotente; saida sem LF continua sem LF apos o filtro |
| REQ-3/AC-3 payload, eco e protocolo inalterados | `test_shell_app.cpp` (`remote_prompt_literal_contract`, `ssh_mode_preservation_contract`) | Portas SSH gravadas pelo host falso: `ssh_sent == "pwd\n"` sem prompt nem `ssh> `, banda local `written == "pwd"`, nenhum eco local, `ssh_password` vazio e `host_key_accepted == 0` num comando conectado, `reset_ssh_filter()` disparado, compositor armado com o payload cru (feed do eco exato nao devolve LF e desarma), `composer_discards == 0`, linha vazia envia so `\n`, senha por `ssh_send_password("hunter2")` sem tocar o PTY, TOFU por `ssh_accept_host_key()`; prompt remoto que volta pelo fluxo diverge do payload e nao retorna ao payload |
| REQ-SSH-02/AC-2 (LF fora do scrollback) | `local_prompt_contract.py` (`visual_separator_contract`), `test_terminal_output_contract.py` | `s_output.push_back` inexistente na UI; `s_output` so sofre `append`/`erase` em `append_output`, e `get_rendered_output()` nao escreve LF fabricado no scrollback |
| AC-4 cursor, reserva e scrollback | `test_shell_app.cpp`, `test_prompt_behavior.py`, `test_terminal_output_contract.py` | `cursor_chars() == utf8_char_count(marker) + <codepoints visiveis>` para ASCII e UTF-8 (`p\xC3\xA9\xE2\x82\xAC`, paradas 0/1/3/6) nas duas superficies, com o prompt local quando desconectado e prompt zero quando conectado, cursor em casa, clamp no prefixo oculto, `reserved() == text().size() == marker + fitted_line`, `fitted_line.size() <= 12288 - marker.size()` (com `marker` vazio no modo conectado, a linha ajustada ocupa o limite cheio); no seam do dispositivo, `get_rendered_output()` apara por `view.reserved()` e `render_terminal()` posiciona por `utf8_char_count(output) + view.cursor_chars()`; o harness do separador afirma `scrollback + text().size() <= 12288` e que o cursor relativo continua dentro da area renderizada |

### Gap da fila de saida SSH (REQ-01..REQ-04 / AC-01..AC-04)

Um descarte na fila de eventos deixa o filtro ANSI com uma sequencia pela
metade (`ESC[01;` pendente). Sem sinal, os bytes de parametro seguintes
(`34m`) eram absorvidos silenciosamente; com sinal, sao lidos como texto. A UI
porta um **epoch monotono de descarte**: `mark_ssh_event_discarded()` incrementa
o contador saturante do descarte *e* avanca `s_ssh_discard_epoch`; todo evento
enfileirado recebe o epoch corrente em `discard_epoch`; e `process_ssh_events()`
ressincroniza o filtro com `reset_ssh_output_filter()` quando encontra um epoch
acima de `s_ssh_applied_discard_epoch`, descartando somente a cauda ANSI incerta
sem reconstruir nem sintetizar bytes. Tres perdas publicam epoch novo: overflow
do produtor (`uxQueueMessagesWaiting >= capacity - 1`), payload acima do
contrato de transporte (`k_ssh_event_data_limit` = 1023) e a eviccao de um
evento de dados feita para
dar lugar a um evento de estado (que e re-selada com o epoch do descarte). A
filtro de geracao stale roda **antes** da guarda, entao um evento obsoleto nao
consome o epoch. `ssh_connect` adota o epoch corrente apenas em `ESP_OK`, para
que uma sessao nova nao herde um reset pendente. O reset toca **apenas** o
filtro: o compositor de linha permanece armado, preservando a regra de eco. A
producao nao trata CSI/OSC de 8 bits (`0x9B`/`0x9D` nao tem estado na maquina
de sequencias), portanto `C2 9B` e o byte cru `9B` permanecem texto opaco,
preservados byte a byte; a remocao de CSI 8-bit so pode ser exigida depois que
a producao a tratar.

A ressincronizacao vai alem de devolver o filtro a GROUND: `resync_after_gap()`
arma o descarte de uma cauda SGR plausivel `[0-9;]*m` com orcamento de 16 bytes
de parametro, para que a parte do prompt que o gap deixou pela metade (`34m`)
nao vaze como texto. O primeiro byte fora da classe e reprocessado em GROUND, o
que torna a heuristica one-shot e fail-safe (nada e reconstruido e o consumo
nunca e indefinido); `flush()` desarma a cauda, entao o reset puro do consumer
nao basta e a UI precisa chamar `resync_after_gap()` explicitamente.

Rastreabilidade do seam de gap (host, sem hardware):

| REQ/AC | TEST | Evidencia |
| --- | --- | --- |
| REQ-01/AC-01 prompt ANSI sem perda, fluxo inteiro | `test_ssh_output_gap.py` (`req01_ansi_prompt_is_lossless`) | Sentencas de `on_ssh_data`/`process_ssh_events`/`process_ssh_data` compiladas verbatim contra o filtro real: `ESC[01;34m~$ ESC[00m` (16 bytes) rende exatamente `~$ `, sem `\x1B` e sem `01;34`/`34m` como texto, com `drop_data == 0`, `drop_state == 0` e `applied_discard_epoch == 0`; o pump nunca repinta de forma sincrona (marca `s_terminal_output_dirty` e deixa o timer coalescer) e re-drenar a fila nao duplica byte |
| REQ-01/AC-01 fragmentacao | `test_ssh_output_gap.py` (`req01_ansi_prompt_is_lossless`), `test_terminal_filter.cpp` (`test_ansi_prompt_is_lossless_and_partition_invariant`) | Toda biparticao do prompt (0..16) e toda tripartition (pares de fronteira) produzem `~$ `; entrega byte a byte com drain por byte tambem; o filtro puro confirma o mesmo texto para `step` de 1 a 16 e para o fluxo real `user@host:~$ ls -la` seguido de um segundo prompt |
| REQ-02/AC-02 gap sinalizado e cauda ambigua descartada | `test_ssh_output_gap.py` (`req02_gap_before_parameter_tail_is_signalled`, `req02_gap_discards_the_uncertain_ansi_tail`) | Controle sem sinal: `ESC[01;` + `34m~$ ESC[00m` engole `34m` e devolve `~$ ` (o reset nao aconteceu). Com sinal: `drop_data` incrementa, `epoch` avanca, o evento seguinte recebe o epoch e o reset real ocorre — a cauda incerta e descartada e o prompt chega limpo (`~$ `, nunca `34m~$ `), nenhum `\x1B` vaza, nem `01;` nem `34m` aparecem como texto e drenar a fila vazia nao muda nada; um segundo gap rearma o mesmo comportamento |
| REQ-02/AC-02 cauda bounded `[0-9;]*m` | `test_ssh_output_gap.py` (`req02_gap_discards_the_bounded_parameter_tail`), `test_terminal_filter.cpp` (`test_gap_resync_discards_only_the_bounded_ansi_tail`) | No seam: gap + `34m~$ \x1B[00m` rende `~$ `; cauda sem `m` e fragmentada (`01;` + `34` + `~$ `) tambem e descartada; 18 digitos perdem exatamente os 16 primeiros e deixam `77`; um fluxo que nao comeca por parametro (`user@host:~$ 34m\r\n`) e entregue inteiro; SGR completo depois do gap e SGR fragmentado depois do gap continuam removidos. No filtro puro: `user@host:\x1B[01;` + gap + `34m~$ \x1B[00m` = `user@host:~$ ` sem `34m`/`01;`; fronteira do orcamento (`15` parametros + `m` = cauda, `16` parametros + `m` deixa o `m` como texto), `;` na mesma classe; ESC, byte alto e C0 cancelam a cauda e sao reprocessados (`\xC3\xA9 caf\xC3\xA9` intacto, `\x07abc` = `abc`); CR pendente antes do gap nao vira LF fantasma; `flush` desarma a cauda (`34` + flush + `m~$ ` = `m~$ `) e sem gap `34` continua texto |
| REQ-02/AC-02 gaps repetidos rearmam | `test_ssh_output_gap.py` (`req02_repeated_gaps_rearm_the_tail_discard`), `test_terminal_filter.cpp` (`test_gap_resync_discards_only_the_bounded_ansi_tail`) | Duas perdas seguidas sem byte entre elas descartam **uma** cauda (`34m34m~$ ` seria o sintoma de um rearma duplo) e um terceiro gap rearma de novo; tres rodadas com CSI pendente cortado pela perda mostram o prompt uma vez e a cauda nunca (`~$ ~$ ~$ ~$ ~$ `), com `applied_discard_epoch` avancando uma vez por perda; no filtro puro, tres `resync_after_gap()` seguidos rendem o mesmo texto incremental |
| REQ-02/AC-02 guarda uma vez por epoch | `test_ssh_output_gap.py` (`req02_gap_guard_fires_once_per_epoch`) | Dois eventos com o mesmo epoch: o primeiro resincroniza (o CSI pendente passa aGROUND) e o segundo nao — prova observavel, porque um segundo reset transformaria os parametros engolidos em texto vazado; `applied_discard_epoch` avanca uma unica vez e um terceiro par com o mesmo epoch continua engolido |
| REQ-02/AC-02 evicção por evento de estado | `test_ssh_output_gap.py` (`req02_state_eviction_is_a_signalled_gap`) | Com a fila no teto de transporte, a transicao seguinte e a ultima a ser observada; `drop_data == 1`, `drop_state == 0`, `epoch == 1`, e o `discard_epoch` re-selado faz o consumidor ressincronizar, com a cauda `34m` descartada e o prompt exibido como `~$ ` — o contraste com o controle da mesma funcao prova que o reset veio do epoch, nao de acaso |
| REQ-03/AC-03 UTF-8 preservado (incluindo `C2 9B`) | `test_ssh_output_gap.py` (`req03_utf8_and_eight_bit_csi_are_opaque_text`), `test_terminal_filter.cpp` (`test_eight_bit_csi_bytes_stay_opaque_text`) | Nove fluxos (2, 3 e 4 bytes, `usuário@host:~$ café`, `C2 9B`, `9B`, `C2 9D`, `9D` junto do prompt) conferidos byte a byte em **toda** biparticao e byte a byte com drain por byte; `C2` e `9B` em chunks distintos devolvem `C2 9B`; codepoint partido pela fronteira de evento (`caf\xC3` + `\xA9 ...`) e pela fronteira de gap sao preservados sem re-encode — inclusive quando a cauda `34m` e o primeiro byte da cauda depois do gap (`34m\xA9 ok` = `\xA9 ok`), e quando um codepoint de 2, 3 ou 4 bytes comeca no primeiro byte apos o gap e por isso cancela o descarte da cauda; byte 8-bit no meio de um CSI aborta a sequencia e vira texto, sem engolir o vizinho |
| REQ-03/AC-03 CSI 8-bit so se a producao tratar | `test_terminal_output_contract.py`, `test_terminal_filter.cpp` | `0x9B` e `0x9D` ausentes do filtro (fonte e header); `C2 9B0;t\x07x` devolve `C2 9D0;tx` (o byte OSC de 8 bits **nao** abre varredura OSC, so o BEL e descartado), e `9B 34m` devolve `9B 34m` como texto — a evidencia e transparencia, nunca remocao |
| REQ-04/AC-04 fila cheia e contrato de transporte | `test_ssh_output_gap.py` (`req02_gap_before_parameter_tail_is_signalled`, `req04_transport_chunks_up_to_the_limit_arrive_intact`/TEST-SSH-02, `req04_oversized_payload_is_rejected_fail_closed_and_signalled`/TEST-SSH-03) | Overflow no teto do produtor (`capacity - 1`) e payload acima de `k_ssh_event_data_limit` (derivado de `sizeof(rx_buffer) - 1` = 1023 bytes) contam como perda de dados e publicam epoch; um chunk de exatamente 1023 bytes e um chunk valido e chega integral, sem truncamento, sem drop e sem epoch; 1024 bytes ja estao fora do contrato e sao rejeitados sem copiar nada (`queued() == 0`), e o mesmo vale com a fila cheia (uma unica perda, nao duas); a rejeicao nao enfileira evento, logo o epoch fica pendente e o proximo chunk valido ressincroniza o filtro (prompt como `~$ `, nunca `34m~$ `); `data == nullptr` e `length == 0` sao inertes |
| REQ-04/AC-04 geracao stale | `test_ssh_output_gap.py` (`req04_stale_generation_is_skipped_before_the_gap_guard`) | Eventos da geracao 6 (dados e estado) com epoch 1 sao descartados sem tocar o scrollback, sem chamar `process_ssh_state` e **sem** arrastar `applied_discard_epoch` (fica 0); a geracao corrente consome o epoch pendente e resincroniza |
| REQ-04/AC-04 fila so de estados e contadores separados | `test_ssh_output_gap.py` (`req04_state_only_queue_keeps_counters_separate`) | Com a fila cheia so de estados, `drop_state == 1` e `drop_data == 0`, o epoch avanca (a evicção e sinalizada) e nenhuma transicao e trocada por outra: as enfileiradas aparecem uma vez cada em ordem FIFO e a perdida esta ausente |
| REQ-04/AC-04 sync do epoch no connect | `test_ssh_output_gap.py` (`req04_connect_adopts_the_current_discard_epoch`) | `ESP_FAIL` nao adota nada (geracao e `applied_discard_epoch` intactos); `ESP_OK` adota o epoch corrente e a nova geracao; o primeiro evento da sessao nova roda sem reset herdado (o CSI continua pendente, logo `34m` continua engolido) |
| REQ-04/AC-04 payload e eco invariantes | `test_ssh_output_gap.py` (`req04_gap_reset_preserves_the_payload_and_echo_invariants`, `req04_only_the_explicit_flush_disarms_the_composer`), `test_terminal_output_contract.py` (T-GAP-03) | Com o compositor armado e o eco partido (`pw`), um gap sinalizado no meio **nao** desarma o casamento: o eco completo nao devolve LF fabricado, o comando aparece uma vez na banda, e a divergencia pos-gap libera prefixo + byte divergente + resto uma vez cada (`ls -laX\n`); um segundo `begin()` enquanto ha pendencia e recusado; so `discard_ssh_line_composer()` (flush explicito) desarma; `process_ssh_events` referencia `reset_ssh_output_filter()` uma unica vez e nao menciona o compositor |
| REQ-01/03 e REQ-04/AC-04 scrollback sob chunks de transporte | `test_ssh_output_gap.py` (`req04_full_chunks_respect_the_scrollback_budget`/TEST-SSH-04) | Doze chunks de 1023 bytes (12276) cabem no scrollback de 12288 e o decimo terceiro e aparado em vez de crescer o buffer; com o excesso de 4 bytes caindo no byte de continuacao de um codepoint, a poda remove os 5 bytes do codepoint inteiro e so sobra ASCII valido; `drop_data`, `drop_state` e `epoch` permanecem em zero durante a sonda, que e de orcamento e nao de overflow |
| Fronteira nao linkavel do gap | `test_terminal_output_contract.py` (T-GAP-01/02/03/04) | `discard_epoch` no elemento, `s_ssh_discard_epoch`/`s_ssh_applied_discard_epoch` com CAS saturante, 3 + 2 sítios de `mark_ssh_event_discarded` com contadores exatos, ausencia de `compare_exchange_weak` nos dois callbacks, one-liner `if (s_ssh_event_slot.generation != s_ssh_expected_generation) continue;` antes da guarda de `discard_epoch`, e `s_ssh_applied_discard_epoch = current_ssh_discard_epoch();` uma unica vez, dentro de `if (result == ESP_OK)`; T-GAP-04 fixa `s_ssh_output_filter.resync_after_gap()` uma unica vez e depois da guarda de epoch, alem do contrato do header (`void resync_after_gap();` e `k_gap_parameter_limit = 16`) |

Riscos residuais deste seam (nao fixados como invariante, apenas documentados):
um overflow de fila so de estados tambem remove o estado mais antigo que a
eviccao tentava substituir, portanto custa duas transicoes e contabiliza uma;
e `s_ssh_discard_epoch` satura em `UINT32_MAX`, caso em que o sinal deixa de
avancar (inviavel em host sem custo proibitivo de tempo). A cauda descartada tem
orcamento de 16 bytes de parametro e o terminador fecha a cauda **dentro** desse
orcamento, portanto um SGR com exatamente 16 parametros deixa o `m` como texto
(no maximo 1 byte visivel, nunca laco) — fronteira fixada por
`test_gap_resync_discards_only_the_bounded_ansi_tail`, porque um SGR real com 16
parametros e practicamente inexistente. Cobertura de runtime
real — fila saturada sob carga SSH de verdade, eco partido no dispositivo —
permanece validacao de hardware pela ponte Serial-JTAG.

### Wi-Fi

| Arquivo | Simbolos/contrato | Papel |
| --- | --- | --- |
| `components/cyberdeck/src/apps/wifi/wifi_mgr.cpp`, `components/cyberdeck/include/apps/wifi/wifi_mgr.h` | API `wifi_mgr_*`, `wifi_mgr_scan_passive`, `wifi_event_worker`, `net_worker`; REQ-SURVEY-08 / AC-08 | Adaptador ESP-IDF para conexão, desconexão, scans e callbacks. `wifi_mgr_scan` preserva `esp_wifi_scan_start(NULL, false)`; `wifi_mgr_scan_passive` fornece configuração survey-specific com `WIFI_SCAN_TYPE_PASSIVE` e dwell explícito `WIFI_PASSIVE_SCAN_DEFAULT_TIME` (360 ms no ESP-IDF 5.5.5 local). A coleta existente limita cada chamada a `WIFI_SCAN_MAX_APS=16`; wiring coberto estruturalmente por `test_wifi_survey_integration_contract.py`, não prova rádio real. |
| `components/cyberdeck/src/apps/wifi/wifi_mgr.cpp` (`wifi_mgr_{add,remove,set}_state_callback*`, `wifi_mgr_process_state_callbacks`), `cyberdeck_service_ports.cpp`, `cyberdeck_ui.cpp` (`on_wifi_state`, `destroy_ui_resource_handles`) | W: listener bounded remove/ACK | `wifi_mgr_remove_state_callback_bounded` exige timeout/ACK, idempotência e rejeição reentrante; o dispatch publica/limpa o marcador de task sob o listener mutex. O teste `test_wifi_state_callback_remove_contract.py` pina a remoção real, o registro/remoção de `on_wifi_state`, a preservação dos subscribers, handoff aos runners e o fail-closed da UI; `test_wifi_start_runner_contract.py` cobre o binding e a política do start. Estado atual: manager monta portas e delega a stop/start runners que compartilham um único seam; o start usa budget 10.000 ms para esperas controladas, rollback consome o saldo e erro/timeout retém recursos em quarentena, sem retry/reboot automático; reset da fila falho aborta antes de resume/notify/OK; STOP-03/R4 corrigidos: rollback join publica `worker_join_pending` ANTES de `quarantined`, o stop retry retoma o join com deadline novo, a invalidacao de tokens/timers/handlers roda tambem no retry (unregister flag-guarded, sem double-free) e o ACK do stop seta `s_started=false` antes de `stopped`; `join_worker` so zera o handle apos o ACK. O contrato endurecido passa; mutacoes M1 (invalidacao so no inicial), M2 (ACK sem `s_started`) e M3 (fase depois de quarentena) sao detectadas. Quiesce ACK, fases worker_join/listener_quiesce, retry sem repetir join, deadline global via `remaining_ms`, mutex/fila/4 slots retidos, sem `reset`, UI/time_sync/screenshot removem seus proprios slots, reentrancia, UI fail-closed, `xQueueReset` antes de resume e `notify_state` pos-resume estao estruturais verdes. Manager e estrutural (sem fake ESP/FreeRTOS TU); o harness registry real 168/0 ASan/UBSan/TSan cobre a sequencia stop/start/slots, nao a fila/fases FreeRTOS; nao prova radio/device. |
| `components/cyberdeck/include/apps/wifi/cyberdeck_wifi_state_listener_registry.h`, `components/cyberdeck/src/apps/wifi/cyberdeck_wifi_state_listener_registry.cpp`, `tests/host/keymap/wifi_listener_registry_harness/{Makefile,test_*.cpp,shim/apps/wifi/wifi_mgr.h}` | listener registry puro + harness host | Quiesce de admissao para W-retry (registry-only): `quiesce_dispatch(timeout_ms)` fecha a admissao para a geracao de stop (atomicos seq_cst com double-check, entao um entrant que perde a corrida desiste), espera por callback em voo E por entrantes admitidos aguardando o mutex sob UM deadline de parede UNICO, medido pelo relogio monotonic injetado em `hooks::now_us` (producao: `esp_timer_get_time`; host: `std::chrono::steady_clock`): o poll de entrantes cede fatias de 1 ms no lock injetado e a aquisicao final do lock consome o SALDO do MESMO orcamento (contar fatias nao prova tempo decorrido); saldo zero nunca espera. Responde `ack`/`timeout`/`invalid_state`: `ack` = nenhum callback roda ate `resume_dispatch()` e o mutex nao fica retido; `timeout` reten ca slots/ordem (admissao segue fechada, fail-closed) para retry; `invalid_state` = sem hooks de lock, sem relogio monotonic injetado ou `UINT32_MAX` (e ai nada fecha); `timeout_ms == 0` nao tenta o lock. ACK so com entrantes zerados E lock adquirido dentro do deadline (nenhum ACK pos-deadline). `resume_dispatch()` so reabre quiesced+sem entrante (gate de start valido e do chamador); `dispatch` com admissao fechada devolve o resultado `quiesced` de dispatch (entrante admitido completa a passada inteira: sem perda de notificacao) e `add` devolve `add_result::invalid` enquanto a remocao seletiva (`remove_bounded`) continua permitida. Producao chama quiesce/resume no stop/start do wifi_mgr (wiring 14:12); harness host agora cobre busy→timeout→retry ACK, sem callback pos-ACK com 2 threads concorrentes, entrante admitido enfileirado no lock (quiesce NAO ACK; ambos terminam; retry ACK), holder nao-dispatch (add/remove/reset) que impede ACK falso no lock final, add/remove durante quiesce e 4 slots/ordem preservados com resume. Deadline unico implementado e verificado: o teste de deadline (200 ms com entrante ocupando ~48 ms) mede 200–201 ms e e assertado <=205 ms (antes ~248 ms). Ha 168 checks no harness, ASan/UBSan/TSan verdes, incluindo busy->timeout->retry ACK, nenhum callback pos-ACK, holder nao-dispatch sem ACK falso, add/remove durante quiesce, 4 slots/ordem com resume, a sequencia stop/start normal do manager (4 slots, um em voo, timeout->retry ACK, sem callback no intervalo, mesmos slots/ordem), relogio para tras/wrap sem ACK falso, timeout zero sem lock, deadline exato sem lock e aquisicao final tardia sem ACK, alem de timeout grande sem overflow de 32 bits. Limites: `wifi_mgr` stop/start/fila ainda RED (contrato W de manager) e nao prova FreeRTOS/device. |
| `components/cyberdeck/src/apps/wifi/wifi_storage.cpp` | armazenamento de redes | Persistencia de SSID/credencial no SD; senhas nao sao exibidas nem registradas. |
| `components/cyberdeck/src/apps/wifi/cyberdeck_wifi_menu.cpp` | `cyberdeck_wifi_search_menu` | Modelo/renderizacao pura do menu de busca e redes salvas. |
| `components/cyberdeck/src/apps/wifi/cyberdeck_wifi_state_machine.cpp` | `state_machine` | Estados search/saved/password/connecting/forget e acoes derivadas. |
| `components/cyberdeck/src/apps/wifi/cyberdeck_wifi_event_dispatch.cpp` | `event_dispatch` | Snapshots bounded de `GOT_IP`/`LOST_IP`, tokens, ack, retry e invalidacao; `admit_got_ip` distingue accepted, unavailable, stale, duplicate e full sem mudar a API booleana legada. |
| `components/cyberdeck/src/apps/wifi/cyberdeck_wifi_persistence_queue.cpp` | `persistence_queue` | Fila bounded com ownership, retry, acknowledge, wipe e teardown. |
| `components/cyberdeck/src/apps/wifi/cyberdeck_wifi_persistence_coordinator.cpp` | `persistence_coordinator`, `portal_predrain` | Worker que serializa persistencia/ACK e núcleo compartilhado B1 de fence sticky, snapshot/decisão, freeze e deadline de ticks; o manager mantém mutex FreeRTOS e efeitos de rádio. |
| `components/cyberdeck/include/apps/wifi/cyberdeck_wifi_survey.h`, `components/cyberdeck/src/apps/wifi/cyberdeck_wifi_survey.cpp` | `cyberdeck_wifi_survey::session`, `observation`, `network`; REQ-SURVEY-01..07 / AC-01..07 | Modelo bounded em RAM: duração 10–120 s (default 30), até 6 scans sequenciais, até 32 redes únicas acumuladas e tendências count/min/avg/max efêmeras; consolida por BSSID, ordena RSSI e desempata deterministicamente. Cada lote de entrada suporta até 16 resultados do manager; 32 é limite acumulado, não garantia de descobrir todos os APs em ambiente denso nem >16 em um único scan. Export versionado até 8192 bytes com identificadores mascarados por padrão. TU real exercitado por `test_wifi_survey.cpp`; cenários e limitações em `wifi_survey_traceability.md`. |
| `components/cyberdeck/src/platform/display/cyberdeck_ui.cpp` | `process_wifi_survey`, `on_wifi_survey_scan_done`, `cancel_wifi_survey_scan`, `wait_wifi_survey_callback`, `drain_wifi_survey_scan_results`; REQ-SURVEY-02,05..07 / AC-02,05..07 | Teardown limpa/invalida a sessão, cancela scan e espera até 1 s por callback com sequência correspondente; após quiescência drena resultados e elimina queue/mutex/semaphore. Timeout preserva handles em quarentena. Export mantém confirmação explícita (masked por padrão e unmasked separado), registra motivos síncronos de rejeição sanitizados e marcos accepted/started/completed do worker, sem SSID/BSSID/payload/path; falha do persist_document registra stage genérico e errno capturado. ACK terminal de sucesso só é publicado após persist_document retornar sucesso da transação publicada. |
| `components/cyberdeck/src/apps/wifi/cyberdeck_wifi_audit.cpp`, `components/cyberdeck/include/apps/wifi/cyberdeck_wifi_audit.h` | `cyberdeck_wifi_audit::audit_controller`, `persist_document` | Worker FreeRTOS da auditoria da associação local e backend compartilhado de exportação. O audit mantém snapshot/render/formato key=value atual; `persist_document` aceita somente política enumerada audit/survey, valida path e encaminha I/O por task backend bounded. O adapter retém ownership do request até liberação; `export_backend_busy` serializa audit e survey/quarentena após timeout. A transação adquire lease WRITE global e só retorna sucesso após publicação/persistência concluída. |
| `components/cyberdeck/src/apps/wifi/cyberdeck_wifi_audit_persistence.cpp`, `components/cyberdeck/include/apps/wifi/cyberdeck_wifi_audit_persistence.h` | `destination_policy::{audit,survey}`, `audit_persistence`; REQ-SURVEY-06..07 / AC-06..07 | Núcleo transacional único com allowlist fechada de `/sdcard/wifi-audit/` ou `/sdcard/wifi-survey/`; payload audit até 2048 e survey até 8192 bytes. Policy inválida, path cross-policy e destino não autorizado falham fechado. Compartilha lease/fence WRITE, sidecars `.tmp`/`.bak`, recovery fail-closed e rollback FatFS, sem paths livres nem promessa de replace atômico POSIX. `test_wifi_audit_persistence.cpp` preserva regressões audit e cobre survey; `wifi_survey_traceability.md` mapeia TEST-PERSISTENCE-POLICY e limites da fixture host. |
| `components/cyberdeck/include/apps/wifi/cyberdeck_wifi_survey_export_lifecycle.h`, `components/cyberdeck/src/apps/wifi/cyberdeck_wifi_survey_export_lifecycle.cpp` | `cyberdeck_wifi_survey_export::lifecycle`, `lifecycle_ops`, `admission`, `token_terminal`, `quiesce_result`; NEG-SURVEY-QUIESCE-01..11 | Domínio único de lifecycle/admissão do owner `wifi_survey_io`: um mutex cobre fence + `admit`+`enqueue` + `commit`+`start_gate`; admissão pós-fence é `denied` sem enqueue/busy; commit pós-fence nunca dá a gate (token `cancelled`, job gated acordado com cancel marker) e devolve `false`, então `controller::confirm` resolve `admission_result::cancelled` e limpa `active_` (nunca fica preso, sem sucesso falso nem persist); `take_cancelled` impede persist/lease do job não confirmado; `persisted(token, ok)` é o ACK de I/O independente do pump (sucesso durável `published`, nunca rebaixado; cancelado nunca sobrescrito); `quiesce(timeout_ms)` fecha o fence, resolve o gated sem persistir, chama `cancel_gate`+`wake_worker`, espera a saída do worker num único deadline absoluto (clock regressivo nega), `0` nega sem tocar recursos, timeout sticky sem liberar/deletar task, 2ª chamada concorrente `busy`, pós-sucesso idempotente e fence sticky por boot. Sem LVGL/rádio/SD/grant/listener/ACTIVE. TU real exercitado por `test_wifi_survey_export_lifecycle.cpp`; wiring real validado por `test_wifi_survey_quiesce_contract.py`. |
| `tests/host/keymap/test_wifi_survey.cpp`, `test_wifi_survey_integration_contract.py`, `wifi_survey_traceability.md` | TEST-SURVEY-SESSION/TIMING/RESULTS/BOUNDS/TREND/CANCEL/EXPORT/PERSISTENCE/SAFETY/LIFECYCLE, TEST-AUDIT-HOST-COMPILE, TEST-PERSISTENCE-POLICY, TEST-SURVEY-DWELL, TEST-HELP-GOLDEN; REQ-SURVEY-01..08 / AC-01..08 | A matriz registra cenários, evidência focada e limites. `test_wifi_survey` exercita o TU real do modelo; `test_wifi_audit_persistence` exercita a transação real com fixture host. `test_wifi_survey_integration_contract.py` cobre wiring estrutural, inclusive ciclo de vida sem runtime FreeRTOS. Última execução focada registrada na matriz: survey 178 checks e persistence 507 checks; gcovr focado 228/296 branches (77%) e 280/436 (64%), total 508/732 (69%). Isto não é cobertura global nem comprova o gate global. Rádio real, FatFS e execução FreeRTOS permanecem sem validação física. Manager limita a 16 resultados por scan e survey acumula até 32, sem garantia de inventário completo em ambiente denso. Os alvos focados e seu detalhamento ficam em `tests/host/keymap/wifi_survey_traceability.md`. |
| `components/cyberdeck/src/platform/networking/cyberdeck_net_coordinator.cpp` | `cyberdeck_net_coordinator` | Gating de timers e teardown idempotente de Wi-Fi/SSH. |
| `tests/host/keymap/test_net_session_ipc_contract.py` | contrato estrutural IPC SSH/Wi-Fi | Verifica eventos tipados bounded, fila de quatro itens, descarte nao bloqueante, consumo no `net_worker` e ausencia de chamadas/includes diretos ou montagem de storage no cliente SSH; incluido no agregado host. |
| `tests/host/keymap/test_wifi_evt_worker_lifecycle_contract.py` + `tests/host/keymap/Makefile` | contrato estrutural do rollback do `wifi_evt_worker` | Confirma criação dos sinais de stop/quiescencia, wake, join antes de destruir recursos e retenção/quarentena em timeout. Cobre somente o sub-recorte seguro do rollback; não cria stop público nem altera `net_worker`/Screenshot. |

O callback de `GOT_IP` somente publica snapshot. Trabalho pesado, SNTP,
persistencia e notificacao da UI ocorrem no contexto apropriado. Tokens
monotônicos impedem callbacks atrasados de alterar uma tentativa nova.

## Diagnóstico explícito de rede

- `components/cyberdeck/include/apps/network/cyberdeck_netdiag_app.h` e
  `src/apps/network/cyberdeck_netdiag_app.cpp` implementam a app compilada
  `cyberdeck.netdiag`. É demand-started pelo comando shell `netdiag`, depende
  de event log/Wi-Fi e exige grant `network`; usa worker único, alvos bounded,
  resultado consultável/cancelamento e status local da interface STA. `cancel`
  e `result` são atendidos antes da verificação de worker ocupado: cancelamento
  publica imediatamente o estado lógico no controller, sem tocar nos recursos
  que o worker ainda possui; novas operações seguem bloqueadas até completion/reap.
  Stop timeout
  mantém worker/grant/controller vivos e recusa operações e restart até
  `wait_worker` confirmar completion; o handle é reaped uma única vez e stop
  pendente é finalizado antes da próxima inicialização.
- `cyberdeck_netdiag_controller.{h,cpp}` é o controller puro compilado no host
  pelo `test_netdiag_controller`; seu discriminant escolhe uma ação explícita:
  DNS isolado, TCP (DNS interno para conectar seguido de TCP) ou HTTPS sem
  chamadas DNS/TCP separadas. `netdiag_traceability.md` registra os cenários
   focados. `test_netdiag_app.cpp` liga os TUs reais da app, controller,
   runtime, adapters DNS/TCP/HTTPS e dependências com shims externos; cobre
     grant ausente/revogado, dispatch, concorrência, resultados, cancelamento,
     coexistência do comando SSH, falha de criação, boundary de rate limit,
     callback DNS tardio e quarentena em timeout/reap. O scheduler host é
     determinístico e não executa rede real; HTTP/TLS é simulado, portanto não
      prova conectividade nem TEST-ND-08. O timeout/restart regression exige
      recusa até completion/reap; o cancelamento lógico permanece visível ao
      poll de resultado e não libera recursos do worker.
   `tools/coverage_scope_guard.py` classifica app/controller/adapters como
   obrigatórios cobertos (não allowlist), e `test_coverage_scope_guard.py`
   rejeita ausência do TU da app; o agregado com GCC/gcov 13.4 local passou
   o gate gcovr (86,5% linhas, 94,9% funções e 59,3% branches). TEST-ND-08
   passou no Quality Gate dos commits `dbe3a94` (`38916411814`) e `8e41338`
   (`38918012957`, tentativa 2); commits posteriores exigem novo gate. O teste
   físico dirigido está registrado em `netdiag_traceability.md`. Não implementa
   ICMP/ping nem scan.

### Bluetooth LE no ESP32-C6 hospedado (REQ-BLE-001..014)

`address_type` é preservado entre `cyberdeck_ble_types`, ações, eventos e store,
incluindo public, random static, RPA e NRPA. `ble_mgr` usa scan NimBLE de 5000 ms
com parâmetros zero e filtro de duplicatas, parse bounded por `ble_hs_adv_parse_fields` e
agregação ADV/SCAN_RSP por endereço + tipo; somente o anúncio primário define
`connectable`.

O lifecycle do `ble_mgr` possui uma barreira de quiescência separada do ACK de
STOP: a task só sinaliza após sua última operação em filas, mutexes e estado de
lifecycle; `ble_mgr_stop` só executa NimBLE teardown e destrói recursos depois
dessa confirmação. Em timeout, os handles são preservados.

Após o teste de poweroff de 13/out/2026 revelar abort quando `ble_host` retornava,
a causa foi identificada: a task é criada por `xTaskCreate`, logo não possui o
handle privado que `nimble_port_freertos_deinit()` espera registrar via
`nimble_port_freertos_init()`. A task agora chama `vTaskDelete(nullptr)` após
`nimble_port_run()`; `ble_mgr_stop` solicita a parada via `nimble_port_stop()` e
não deleta a task externa ou concorrentemente. `test_ble_review_regressions.py`
protege esse contrato. Migração física de 20/out/2026: C6 atualizado de 2.12.6
para 3.0.9 por OTA usando temporariamente o host ESP-Hosted 2.13.0; o helper
precisou habilitar `BSP_FEATURE_WIFI` pelo expansor antes de Hosted. Causa
confirmada da falha do firmware final: o construtor auto-inicializava Hosted
antes do `app_main`; a primeira inicialização do expansor, dentro de
`wifi_mgr_start()`, resetava suas saídas e interrompia a alimentação do C6.
Além da alimentação anterior à inicialização, a referência upstream
`examples/mcu_hosted_sdio_sdmmc_combined` identifica o C6 no slot 1 e o SD no
slot 0, mas exige Hosted inicializado primeiro no P4/IDF 6 e substituição dos
callbacks `host.init/deinit` do mount SD por no-op. A inicialização antiga
montava SD antes de Hosted, potencialmente reproduzindo o problema de
compartilhamento do controlador (esp-idf #16233/#17889). Implementado no boot:
NVS/recovery primeiro para decidir safe mode; no boot normal, o prepare
Hosted alimenta o C6 e conecta antes de `bsp_sdcard_mount_hosted()`; o BSP
mantém o controller ao montar/desmontar slot 0. Safe mode pula Hosted.
`wifi_mgr_start()` reutiliza a conexão preparada. Validação física P4 em
21/out/2026: contratos focados, `git diff --check` e build ESP-IDF 6.1 passaram;
firmware `731a462-dirty` gravado em `/dev/ttyACM0` (somente P4; nenhum flash C6).
Boot normal, `safe_mode=false`, `interrupted_boots=0` após 58 s, heap ~31.6 MB;
`ls` listou o conteúdo do SD. Wi-Fi conectou a `AT163032` e obteve
`192.168.68.129`, permanecendo conectado. Duas buscas `bluetooth search` com
Wi-Fi/IP ativo terminaram em `Bluetooth search timed out.` sem dispositivos;
logo, o transporte e Wi-Fi/IP estão validados, mas coexistência BLE+Wi-Fi e
descoberta BLE nesse firmware permanecem FAIL/inconclusivos. No dispositivo, a
captura anterior
mostrou o C6 com `Card init success`,
anunciou capabilities `0x0d` (WLAN + HCI/SDIO + BLE) e versões 3.0.9 pareadas;
não houve novo reset SDIO na captura (uptime ~1m42). Porém, chamadas RPC Wi-Fi
subsequentes não receberam resposta (`esp_wifi_get_mac`/`set_config`), o Wi-Fi
não obteve IP e `cyberdeck.bluetooth` ficou em `start/begin` sem concluir.
Instrumentação temporária de 21/out (removida após a coleta) confirmou que os
RPCs `WifiInit`, `WifiSetMode` e `WifiStart` respondem normalmente, mas pedidos
após `STA_START` são enviados e não recebem resposta; o setup BT repete o RPC
`FeatureControl` por ~260 s antes de falhar. Sem `esp_wifi_start()` o controller
BT e NimBLE sincronizaram, e o scan no Tab5 mostrou 17 dispositivos (99 reports
GAP) via `term.dump`. Nesse teste foi identificado e corrigido um segundo
defeito: stack protection fault da task `ble_mgr` ao receber reports; sua stack
passou de 4096 para 8192 bytes (contrato em
`tests/host/keymap/test_ble_integration_contract.py`). Com BLE iniciado antes da estação, `WifiStart`
expirou, o HCI deixou de responder e houve reset durante rollback; essa ordem
não corrige a coexistência. A ordem normal de Wi-Fi foi restaurada. Na validação
de 21/out, Wi-Fi/IP agora funcionam após Hosted-before-SD, mas duas buscas BLE
com Wi-Fi associado terminaram sem dispositivos. Monitor serial do boot seguinte
isolou a causa: `esp_hosted_bt_host_stack_setup()` completou, C6 3.0.9 foi lido
e controller/HCI ficou pronto; em seguida surgiu `Failed to create BLE host
task`. Vincular `ble_host` a `CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE=4096`
permitiu criar a task e sincronizar o NimBLE com Wi-Fi/IP ativo. Contudo, o
primeiro comando HCI retornou `BLE_HS_EUNKNOWN`; depois `BLE_HS_ETIMEOUT_HCI`
repetiu e `ble_gap_disc` falhou com 21. Causa adicional: `ble_host` estava em
prioridade 4, sem afinidade, divergindo do port NimBLE IDF (`configMAX_PRIORITIES - 4`,
`NIMBLE_CORE`). Também surgiram `eh_sdio: dma_alloc(1024) failed` e
`rx_get_buffer failed`, indicando pressão na memória DMA interna quando Wi-Fi
e BLE compartilham o transporte. Habilitado `CONFIG_EH_HOST_PORT_DMA_PREFER_SPIRAM=y`:
o allocator SDIO alinhado tenta primeiro DMA-capable SPIRAM no P4 e cai para
RAM interna, além da stack NimBLE de 4096 bytes e prioridade/afinidade oficiais.
Stacks de tarefas não devem ir para SPIRAM: o teste causou assert durante acesso
flash. Após reset físico em 21/out, a falha DMA RX não reapareceu, mas o primeiro
HCI Reset retornou `BLE_HS_EUNKNOWN` e `LE Set Scan Enable` expirou
(`BLE_HS_ETIMEOUT_HCI`, sem reports). O teste de isolamento posterior não foi
conclusivo: parar `cyberdeck.wifi` desmontou/indisponibilizou o transporte Hosted
compartilhado; depois surgiram `sdio_get_tx_buffer_num: err 263`/sem créditos no
slave, e o Wi-Fi não reiniciou. Com base no exemplo oficial
`bleprph_wifi_coex`, a inicialização Hosted-BT foi alterada para aguardar
boundedmente Wi-Fi+IP antes de subir o controller (15 s; prossegue sem IP após o
limite). Validado fisicamente em 21/out após build/flash apenas P4: Wi-Fi
conectou a `AT163032`, IP `192.168.68.129`; log confirmou `Wi-Fi ready before
Hosted Bluetooth startup`. Apesar de um `BLE_HS_EUNKNOWN` no primeiro HCI Reset,
NimBLE sincronizou. `bluetooth search` completou com status 0, 88 GAP reports,
15 dispositivos renderizados; sem HCI timeout, falha `dma_alloc` ou reboot,
uptime 54 s. Depois, `WirelessKeyboard 2` foi visto no scan; o usuário realizou
manualmente a conexão/pairing e validou a digitação HID. `ui.dump` mostrou o
ícone Bluetooth conectado, `sys.info` manteve uptime contínuo (16:56) e
`wifi.status` permaneceu associado com IP. Coexistência BLE+Wi-Fi, descoberta,
conexão e entrada HID confirmadas no dispositivo.
Para diagnóstico não invasivo do coprocessador, o esquema oficial Tab5
(`Tab5_Schematics_PDF.pdf`, página 1) mostra J1/C6_ISP: pino 2 = RF_C6_TXD,
pino 6 = GND. A USB Serial-JTAG disponível é apenas a do P4; não há adaptador
USB-UART 3,3 V conectado nem acesso físico ao J1 nesta sessão. Capturar logs
diretos do C6 requer RX 3,3 V no pino 2 e GND no pino 6, sem conectar VCC;
não foi alterado nem gravado o firmware do C6 nesse diagnóstico.

No IDF 6, `ble_mgr_start()` usa `esp_hosted_bt_host_stack_setup()` para subir
controller e associar VHCI/NimBLE; a sequência de controller init/enable abaixo
descreve o caminho legado de IDF anterior. A task `ble_host` usa
`CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE` (4096), com `configMAX_PRIORITIES - 4`
e `NIMBLE_CORE`, conforme o port oficial IDF. Seu stack permanece em RAM interna
porque tarefas executam callbacks NVS/flash; stacks SPIRAM falharam com o assert
`esp_task_stack_is_sane_cache_disabled`. A task de gestão mantém 8192 bytes.

O radio BLE nao e do ESP32-P4: e do coprocessor ESP32-C6 alcancado por
`esp_hosted` (VHCI/HCI), e a stack host roda no P4. Nenhum modulo BLE toca
`lvgl.h`, FreeRTOS, NVS ou BSP, exceto o adaptador. Bluetooth Classic (BR/EDR)
esta fora do escopo e e rejeitado por contrato.

| Arquivo | Simbolos/contrato | Papel |
| --- | --- | --- |
| `components/cyberdeck/include/apps/bluetooth/cyberdeck_ble_types.h`, `components/cyberdeck/src/apps/bluetooth/cyberdeck_ble_types.cpp` | `k_max_name_bytes`, `k_max_address_bytes`, `k_max_devices`, `k_min_rssi`/`k_max_rssi`, `k_passkey_digits`/`k_passkey_modulus`, `k_unnamed_placeholder`, constantes de appearance do Bluetooth SIG, `device_kind`, `device`, `kind_from_appearance`, `kind_label`, `normalize_address`, `sanitize_name`, `display_name`, `clamp_rssi`, `parse_passkey`, `format_passkey`, `mask_passkey`, `device_list` | Tipos puros e modelo de listabounded. Classificacao por `appearance` apenas quando provavel (teclado `0x03C1`, mouse `0x03C2`, fone de ouvido `0x0401`/`0x0408`/`0x0418`/`0x0419`/`0x041A`/`0x041B`); `0x03C0` (HID generico), joystick, gamepad, `0x0400` e qualquer outro valor viram `unknown` em vez de adivinharem. `sanitize_name` converte C0/C1, `U+007F`, `U+2028`/`U+2029` e byte UTF-8 invalido em um unico espaco, limita a 32 bytes e nunca corta uma sequencia UTF-8. `device` nao possui campo de chave, ligacao ou IRK, portanto listagem, snapshot, log e store nao conseguem vazar segredo por construcao. `device_list` deduplica por endereco (RSSI mais forte, primeiro nome nao vazio, `paired`/`connectable` monotonicos), limita a 32 entradas e renderiza `Nome (Tipo, -55 dBm)` de forma deterministica. |
| `components/cyberdeck/include/apps/bluetooth/cyberdeck_ble_state_machine.h`, `components/cyberdeck/src/apps/bluetooth/cyberdeck_ble_state_machine.cpp` | `k_scan_timeout_ms` (10000), `k_pair_timeout_ms`/`k_auth_timeout_ms` (30000), `k_connect_timeout_ms` (20000), `k_max_reconnect_attempts` (3), `screen`, `key`, `notice`, `auth_request_kind`, `pair_outcome`, `action_kind`, `action`, mensagens `k_msg_*`/`k_status_*`, `state_machine`, `owns_input()`, `is_connected()`, `arm_background_reconnect()`, `block_background_reconnect()`, `background_reconnect_armed()`, `has_background_target()`, `background_target()`, `consume_background_attempt()`, `reset_background_cycle()` | Modelo de tela voltado ao usuario, sem I/O e sem chamada de stack, portanto nao pode bloquear a task LVGL. Conclusoes de conexao usam token + marcador in-flight mesmo quando uma busca simultanea muda a tela; apos `connection_finished(token, true)`, a tela volta a `idle` e libera o prompt sem emitir disconnect, enquanto o manager mantem o link, contexto HID e bond; o callback fisico posterior de desconexao continua aceito apenas para o token estabelecido. Sucesso de conexao arma o ciclo background para o peer (`background_armed`, alvo e ciclo zerados); perda espontanea mantem o ciclo armado sem emitir notice; Escape em `connected` ou em `idle` com link ativo (desconexao manual) bloqueia o ciclo ate Enter explicito; `local_key` roteia esse Escape mesmo sem ownership (fora de modais Wi-Fi/SSH/senha) para que a acao `disconnect` alcance o manager; Enter em `paired` re-arma para o bond escolhido. `arm_background_reconnect` (boot/perda espontanea) registra o bond sem tocar tela/tokens/notices; `consume_background_attempt` aplica o teto de 3 por ciclo sem desarmar ao esgotar (novo anuncio via `reset_background_cycle` reabre sem re-arme manual); `block_background_reconnect` mantem bloqueio manual, que so Enter explicito limpa. Callbacks terminais nao geram cancelamentos duplicados, enquanto deadlines geram exatamente a acao de cancelamento correspondente; cancelamento e disconnect preservam endereco/token e `addr_type` exatos (inclusive random/private), inclusive apos `schedule_reconnect`, que copia o tipo para o campo ativo usado por `cancel_connect`; e notices distinguem origem de pareamento, conexao, reconexao e selecao nao conectavel. ENTER em dispositivo nao conectavel mantem results, nao emite acao e publica uma notice fixa/bounded uma unica vez pela deduplicacao existente da UI. `status_line()` usa `display_name()` bounded/sanitizado e o teto de reconexao nao emite nova action. `owns_input()` e o predicado puro de ownership; results/paired vazios liberam o terminal apos a mensagem final. `is_connected()` e o predicado publico somente-leitura de link estabelecido (reflete `connection_established`, sem mutacao), consumido apenas por `refresh_ble_status()` no contexto LVGL para mostrar/ocultar o glyph `LV_SYMBOL_BLUETOOTH` do header. |
| `components/cyberdeck/include/apps/bluetooth/cyberdeck_ble_event_dispatch.h`, `components/cyberdeck/src/apps/bluetooth/cyberdeck_ble_event_dispatch.cpp` | `k_max_pending_events` (8), `ble_event_kind`, `ble_event`, `event_dispatch`, `begin_scan`/`begin_pairing`/`begin_connection` (incluindo ativacao com token externo), `publish_*`, `drain`, `drop_stale`, `reset`, `event_summary` | Seam entre o callback da stack e o modelo de tela. Publica somente snapshots bounded, com fila limitada e overflow fail-closed; o adaptador pode ativar cada geracao com o token emitido pelo modelo, eliminando dominios shadow. Tokens monotônicos compartilhados impedem que callback obsoleto ou de outra geração seja aplicado. `drop_stale` conserva a geracao ativa e a imediatamente anterior por tipo, sem que pairing invalide scan; conexoes copiam endereco e marcador automatico para o snapshot. `event_summary` inclui nome sanitizado/bounded e nunca contem passkey, PIN, link key ou IRK. |
| `components/cyberdeck/include/apps/bluetooth/cyberdeck_ble_background.h`, `components/cyberdeck/src/apps/bluetooth/cyberdeck_ble_background.cpp` + `tests/host/keymap/test_ble_background.cpp` | `cyberdeck_ble_background::scheduler`, `k_window_interval_ms` (10000), `k_restore_retry_limit` (3), `k_token_base` (1<<63) | Observador background de reconexao: restaura bonds NVS uma vez no boot (somente o `last_connected` arma o primeiro ciclo), observa anuncios em janelas de 10 s, conecta apenas peers conhecidos, limita a 3 tentativas por ciclo e reabre com novo anuncio. Opera sobre `cyberdeck_ble::state_machine&` e enfileira comandos `ble_mgr` (scan/cancel); nunca toca LVGL, terminal ou tela. A UI mantem o pump (`on_ble_event`/`process_ble_events`/`ble_submit_actions`) e apenas roteia eventos e preempcao manual para o scheduler; `test_ble_background` cobre o scheduler host. |
| `components/cyberdeck/include/apps/bluetooth/cyberdeck_ble_store.h`, `components/cyberdeck/src/apps/bluetooth/cyberdeck_ble_store.cpp` | `k_max_bonds` (16), `k_max_record_bytes` (96), `k_max_store_bytes` (2048), `k_bond_magic` (`CDB1`), `bond_record`, `store_result`, `encode_bond`, `decode_bond`, `bond_store` (`add`/`update`/`remove`/`find`/`snapshot`/`serialize`/`deserialize`/`clear`) | Persistencia logica de bonds, sem ESP-IDF, NVS ou FATFS; o registro e `addr` + `addr_type` + `name` + `kind` + `last`, nessa ordem fixa. O tipo preserva public/random static/RPA/NRPA; nao existe campo para chave, IRK, LTK ou passkey, e payload com campo desconhecido e rejeitado fail-closed. `deserialize` e atomico. |
| `components/cyberdeck/include/apps/bluetooth/ble_mgr.h`, `components/cyberdeck/src/apps/bluetooth/ble_mgr.cpp` | `ble_mgr_start`, `ble_mgr_stop`, `ble_bond_snapshot_t`, `ble_bonds_copy` | Adaptador ESP-IDF, unico modulo autorizado a falar com a stack BLE do C6 via `esp_hosted`. `ble_mgr_start` executa estritamente `esp_hosted_connect_to_slave()` -> `esp_hosted_bt_controller_init()` -> `esp_hosted_bt_controller_enable()` -> `nimble_port_init()`, registra cada retorno e mantém o boot não fatal; após habilitar o controlador consulta e registra `esp_hosted_get_coprocessor_fwversion()` quando disponível. Falha de transporte/controlador encerra a tentativa sem iniciar NimBLE, sem retry/reset loop. Possui task FreeRTOS dedicada e fila bounded; a UI apenas enfileira. Pair/connect usam o endereco e token da acao, a seguranca inicia por `ble_gap_security_initiate` e so callbacks reais publicam conclusoes; cancelamento/desconexao usam terminacao bounded, OOB e passkeys invalidos falham fechados. O ciclo de vida separa o cancelamento de pairing da conexao autenticada promovida apos o bond: disconnect fisico publica DISCONNECTED real e permite nova conexao. Callbacks GAP e comandos de cancelamento/autenticacao validam a geracao ativa; callbacks stale nao alteram estado nem publicam. Bonds existentes sao atualizados, nao duplicados. `ble_bonds_copy` expõe snapshot bounded de identidade (addr+tipo+nome/kind/last, sem segredo) sob `s_dispatch_mutex` com espera curta e fail-closed, para restauracao NVS no boot pelo observador da UI. O `event_dispatch` fica protegido por mutex entre a task `ble_mgr` e callbacks GAP; a task de gestão usa stack 8192 bytes para reports GAP; `ble_host` usa `CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE` (4096) para preservar RAM interna com Wi-Fi ativo; o drain bounded continua fora da UI. Para o scan, o adaptador infere o tipo de endereco com `ble_hs_id_infer_auto(0, ...)` em vez de fixar `BLE_OWN_ADDR_PUBLIC`, registra inicio/fim e mantem contadores bounded de GAP DISC, cinco tipos aceitos, ignorados, stale/mutex, publicacoes, descartes de dispatch e malformed sem payloads irrestritos. Relatorios `BLE_GAP_EVENT_DISC` dos cinco tipos de anuncio LE (incluindo respostas de scan) sao encaminhados a `scan_report_adv`; tipos desconhecidos sao ignorados. Falha de inicializacao e nao fatal no boot. O teardown `nimble_port_freertos` permanece como follow-up fora desta tarefa. |
| `components/cyberdeck/include/apps/shell/cyberdeck_shell_utils.h`, `components/cyberdeck/src/apps/shell/cyberdeck_shell_utils.cpp` | `CYBERDECK_CMD_EMPTY`, `CYBERDECK_CMD_HELP`, `CYBERDECK_CMD_CLEAR`, `CYBERDECK_CMD_APP`, `CYBERDECK_CMD_UNKNOWN`, `cyberdeck_parse_ssh_target` | Parser reduzido ao que a sessao ainda possui diretamente (`help`, `clear`, `app`, vazio e desconhecido); os seis comandos migrados nunca chegam aqui porque o dispatcher os resolve para o supervisor. `cyberdeck_parse_ssh_target` continua sendo o validador compartilhado do alvo SSH. |
| `components/cyberdeck/include/apps/console/cyberdeck_console_args.h` | `cyberdeck_console::strip_left`, `strip`, `collapse_spaces` | Helpers header-only e puros de normalização de argumentos dos apps de console; sem estado e sem dependência de link. |
| `components/cyberdeck/include/apps/{wifi,ssh,bluetooth,battery,screen,event_log}/cyberdeck_*_console.h` e `src/apps/.../cyberdeck_*_console.cpp` | `cyberdeck_wifi_console::execute`, `cyberdeck_ssh_console::execute`, `cyberdeck_bluetooth_console::execute`, `cyberdeck_battery_console::execute`, `cyberdeck_screen_console::execute`, `cyberdeck_event_log_console::execute` | Camada pura por comando: parsing de subcomandos, mensagens exatas e portas estreitas (`port`) implementadas por adapter da UI. Nenhuma TU inclui LVGL, ESP-IDF, FreeRTOS ou `session::host`; `wifi` e `log` mantêm estado por sessão (`survey_duration_seconds`, `window_lines`). |
| `components/cyberdeck/include/apps/{wifi,ssh,bluetooth,battery,screen,event_log}/cyberdeck_*_console_app.h` | `application::get_manifest`, `execute`, `reset_session_state`, `attach` | Manifestos header-only das seis aplicações de comando (`cyberdeck.wifi.shell`, `.ssh.shell`, `.bluetooth.shell`, `.battery.shell`, `.screen.shell`, `.event_log.shell`): `type = service`, `owns_console = false`, sem dependências, um comando raiz e um `command_help_entries`. `execute()` delega à camada pura e devolve `handled`; funciona mesmo com o serviço homônimo parado ou falho. |
| `components/cyberdeck/include/apps/shell/cyberdeck_shell_help.h` | linha `bluetooth [search|paired]` | Catalogo unico legado de ajuda (12 entradas `[terminal]`): `help`, `clear`, `app`, `pwd`, `cd`, `ls`, `cat`, `touch`, `mkdir`, `rm`, `rmdir`, `poweroff`. Os seis comandos migrados (`wifi`, `log`, `screen`, `battery`, `bluetooth`, `ssh`) sairam do catalogo e sao publicados pelos proprios manifests; a sessao acrescenta ao final comandos unicos de manifests registrados como `[app]`. |
| `tests/host/keymap/contracts/cyberdeck_ble_types.h` | ABI de `cyberdeck_ble_types.h` | Fixture de teste, nao e implementacao de producao. |
| `tests/host/keymap/contracts/cyberdeck_ble_state_machine.h` | ABI de `cyberdeck_ble_state_machine.h` + mensagens `k_msg_*`/`k_status_*` | Fixture de teste; fonte unica das mensagens de terminal e dos deadlines. |
| `tests/host/keymap/contracts/cyberdeck_ble_event_dispatch.h` | ABI de `cyberdeck_ble_event_dispatch.h` | Fixture de teste. |
| `tests/host/keymap/contracts/cyberdeck_ble_store.h` | ABI de `cyberdeck_ble_store.h` | Fixture de teste. |
| `tests/host/keymap/contracts/cyberdeck_help.h` | `kUnifiedHelpText` | Fixture compartilhada, oracle byte a byte de `test_shell_utils.cpp` e `test_help_unification.cpp`; inclui as linhas `bluetooth`, `wifi ... survey` e `screen [on|off|timeout <0-1440>]`. |
| `components/cyberdeck/src/platform/display/cyberdeck_ui.cpp` + `components/cyberdeck/src/apps/bluetooth/ble_mgr.cpp` | `test_ble_ui_timeout_contract.py`, `test_ble_adv_types_contract.py` | Contratos estruturais de regressao para o gate de timeout/renderizacao da UI BLE e para o scan: `advance_time(100)` ocorre exatamente uma vez, incondicionalmente em todo tick antes da fila, enquanto o snapshot de ownership continua governando apenas renderizacao; tambem cobre inferencia do endereco local antes de `ble_gap_disc`, cinco tipos de anuncio LE, anuncios sem nome/malformed bounded e diagnostico fixo sem payload/segredos; ambos sao executados pelo alvo agregado `make -C tests/host/keymap test`. |
| `components/cyberdeck/src/apps/bluetooth/ble_mgr.cpp` + modelos BLE puros | `test_ble_scan_contract.py`, `test_ble_review_regressions.py`, `test_ble_types.cpp`, `test_ble_event_dispatch.cpp`, `test_ble_store.cpp` | Contrato host dos parametros BLE (5000 ms, interval/window zero e filter_duplicates=1), parser oficial bounded, filas/snapshots GAP bounded com `DISC_COMPLETE` terminal não descartável, agregacao ADV/SCAN_RSP sem promover connectable, identidade por endereco+addr_type (public/static/RPA/NRPA), propagacao em eventos/conexao, resultado terminal preservado quando a fila visual excede 8, os tres `ble_gap_connect` usando tipo local inferido, teardown cooperativo, lookup tipado e política `bonds_v2`/legado. O alvo estrutural e os binarios relacionados sao executados isoladamente por `make -C tests/host/keymap test_ble_review_regressions test_ble_scan_contract test_ble_types test_ble_event_dispatch test_ble_store`. |
| `components/cyberdeck/src/apps/bluetooth/ble_mgr.cpp` + `cyberdeck_ui.cpp` + modelos BLE puros | `test_ble_auth_contract.py`, `test_ble_state_machine.cpp`, `test_ble_event_dispatch.cpp` | Contrato host da Fase 1 de autenticacao: valida `DISP`/`INPUT`/`NUMCMP` conforme NimBLE 5.5.5, com decisão booleana por `numcmp_accept` e número NUMCMP somente para exibição, sem inventar `BLE_SM_IOACT_CONFIRM` nem exigir que o host determine a passkey correta; valida gate `host_synced`, formato/comprimento da entrada, stale/duplicado, OOB fail-closed, token/conn_handle/addr_type e consumo one-shot, limpeza, sigilo e deadlines. A Fase 2 HID é coberta pelo contrato dedicado. Executado isoladamente por `make -C tests/host/keymap test_ble_auth_contract test_ble_state_machine test_ble_event_dispatch`. |
| `components/cyberdeck/src/apps/bluetooth/ble_mgr.cpp` + `cyberdeck_ble_event_dispatch.cpp` | `test_ble_hid_contract.py`, `test_ble_event_dispatch.cpp` | Contrato host da descoberta GATT HID: serviço `0x1812`, características relevantes e limites de 8 characteristics/4 CCCDs; contexto `conn_handle` + token/geração com callbacks stale-safe; o recorte do switch usa o `SCAN_START` real da task (não o helper de rejeição pre-sync); desconexão/STOP invalidam a fase; `CONNECTED` é publicado antes do evento adicional `HID_DISCOVERY`; snapshots e diagnósticos não carregam payload, segredo ou valores de atributos; não há parser de report-map, notificações ou injeção de teclas. Executado isoladamente por `make -C tests/host/keymap test_ble_hid_contract test_ble_event_dispatch` e no agregado `make -C tests/host/keymap test`. |
| `components/cyberdeck/src/apps/bluetooth/ble_mgr.cpp` + `cyberdeck_ui.cpp` | `test_ble_runtime_regressions.py` | Contratos host mínimos da regressão de scan preso: preempção só cancela scan ativo, `DISC_COMPLETE` mantém término e recupera slot do dispatch, `BLE_HS_EALREADY` no cancelamento publica término cancelado porque não haverá callback, erro real permanece falha sem liberar reconnect, `advance_time(100)` é chamado incondicionalmente em todo tick antes de observer/fila (com snapshot de ownership anterior ao avanço), resultado não vazio renderiza a lista pelo repaint comum mesmo com `notice_text()` vazio, resultados vazios/timeout preservam o aviso e o prompt volta após liberar ownership; observer é copiado sob mutex e chamado fora da seção crítica; logs de cancelamento/término/observer permanecem fixos, bounded e sem payload/segredo. Executado isoladamente pelo alvo `make -C tests/host/keymap test_ble_runtime_regressions`. |
| `cyberdeck_ble_state_machine.cpp` + `ble_mgr.cpp` + `cyberdeck_ui.cpp` | `test_ble_connection_lifecycle_contract.py`, `test_ble_state_machine.cpp` | Regressão do ciclo pós-conexão: `connection_finished(true)` libera tela/ownership sem ação `disconnect`, o manager retém geração, endereço e `addr_type`, desconexão real/stale não contamina nova geração, reconnect preserva identidade, prompt `/$`/shell/Wi-Fi/SSH permanece disponível e a descoberta HID segue independente. Executado isoladamente por `make -C tests/host/keymap test_ble_connection_lifecycle_contract test_ble_state_machine`. |
| `components/cyberdeck/src/platform/display/cyberdeck_ui.cpp` + `cyberdeck_ble_types.cpp` + `cyberdeck_ble_state_machine.cpp` + `cyberdeck_ble_event_dispatch.cpp` | `test_ble_ui_render_contract.py`, `test_ble_types.cpp` | Contrato host da lista BLE transitória e do status: renderização consulta `state_machine::devices()` atual, marcador deriva da seleção do `device_list`, notice é acrescentado uma única vez por mudança, `advance_time(100)` permanece antes do processamento e setas continuam roteadas, consolidação no histórico ocorre uma única vez ao liberar ownership, ENTER continua roteado ao modelo apenas no path genérico results/paired (o early-return legítimo de auth INPUT/BACKSPACE/ENTER permanece coberto separadamente por `test_ble_auth_contract.py`), prompt local reaparece e Wi-Fi/shell/SSH permanecem fora do ownership BLE; pairing/connecting/connected usam `status_line()` apenas no repaint, auth mostra somente máscara temporária de INPUT, requests não entram em notice/output/history e o resumo de log mascara a passkey. O teste comportamental adiciona 18 itens e verifica seleção/marker nos limites. Executado isoladamente por `make -C tests/host/keymap test_ble_ui_render_contract test_ble_types` e no agregado `make -C tests/host/keymap test`. |

| `components/cyberdeck/src/platform/display/cyberdeck_ui.cpp` + `cyberdeck_font.c` + `cyberdeck_ble_state_machine.cpp` | `test_ble_header_contract.py`, `test_ble_state_machine.cpp::test_is_connected_is_false_until_matching_connected_event` | Contrato host do indicador Bluetooth no header: celula wrapper `s_ble_cell` (`LV_SIZE_CONTENT` x 42, layout none, padding 0, `flex_grow=0`, fundo transparente, pad direito 4 px) com label interno `s_ble_status` (`LV_SIZE_CONTENT` content, `LV_SYMBOL_BLUETOOTH`/U+F293, `lv_obj_set_y` com `CYBERDECK_BLE_HEADER_Y_OFFSET` para o centro visual do Wi-Fi), nasce oculta junto do label, fica antes do Wi-Fi e da bateria sem crescimento, a bateria fixa `pad_left=11` para preservar o gap Wi-Fi→bateria de 15 px, e a visibilidade deriva exclusivamente de `is_connected()` aplicada a celula e ao label. Rastreabilidade da regressao: BUG_REPORT (Bluetooth y=14..32 vs Wi-Fi y=25..41) -> BUG_EVIDENCE (desalinhamento visual medido) -> REQ (centralizar o glyph sem alterar a logica BLE) -> correcao (wrapper content-sized/layout none + offset nomeado) -> TEST (`test_ble_header_contract.py`). O timer BLE avança o modelo a cada 100 ms, processa CONNECTED/DISCONNECTED e atualiza o indicador sem depender de ownership; o teste puro cobre estado inicial oculto, callback válido, callbacks stale e desconexão. Executado isoladamente pelos alvos `test_ble_header_contract` e `test_ble_state_machine`, e integrado ao gate agregado `make -C tests/host/keymap test` após o contrato de renderização BLE e antes dos contratos de autenticação/HID. |
| `components/cyberdeck/src/platform/display/cyberdeck_ui.cpp` + `ble_mgr.cpp` + `cyberdeck_ble_state_machine.cpp` | `test_ble_background_contract.py`, `test_ble_state_machine.cpp::test_background_bond_reconnect_cycles_are_bounded_and_explicit` | Testes de restauração de bonds no boot e reconexao background: NVS `bonds_v2`, alvo somente do ultimo bond conectado, janelas periódicas com 10 s entre fechamentos, scan sem pareamento/sem conexao automatica, matching por endereco+`addr_type` apenas de bonds conhecidos, perda espontanea mantendo o ciclo, teto de tres tentativas por anuncio, novo anuncio reabrindo o ciclo, bloqueio apos desconexao manual ate Enter explicito e rejeicao de callbacks/token stale. A conexão automática cancela discovery antes de conectar e falhas retornam ao observador sem notice interativa. Executado isoladamente por `make -C tests/host/keymap test_ble_background_contract test_ble_state_machine`; nao acessa hardware, radio, simulador ou ponte serial. |
| `tests/host/keymap/test_ble_background_contract.py` + `tests/host/keymap/test_ble_state_machine.cpp` | ciclo de refinamento 2 da reconexao background BLE | O contrato estrutural confirma o intervalo periodico de 10 s sem spin, rearmamento apos `SCAN_FINISHED`, isolamento/cancelamento antes de reconnect, descarte de callbacks stale, nao interferencia de scan/pair/connect manual, matching por endereco+`addr_type`, tokens e gate agregado; o teste comportamental consome exatamente tres tentativas, reabre somente por novo anuncio/ciclo do mesmo peer, preserva `addr_type` e tokens, rejeita callback stale e exige Enter para rearmar apos desconexao manual. |
| `tests/host/keymap/test_ble_bond_name_contract.py` + alvo `test_ble_bond_reconnect` | cobertura focada de bonds/name BLE | Contrato estrutural para restaurar todos os bonds com `last_connected` como primeiro alvo, percorrer os demais em janelas de 10 s, matching por identidade/RPA + `addr_type` sem duplicar, tres tentativas por anuncio/ciclo e bloqueio manual; verifica ausencia de novo PAIR, fila/callbacks/tokens/generation bounded, sanitizacao ADV/SCAN_RSP antes/durante pairing, persistencia NVS, restauracao e exibicao em `bluetooth paired`, mantendo nome vazio como `unnamed`. O contrato individual `test_ble_bond_name_contract` também é executado pelo agregado `test`; o alvo composto `test_ble_bond_reconnect` não é invocado pelo agregado. Para execução focada, use `make -C tests/host/keymap test_ble_bond_name_contract test_ble_bond_reconnect`. |

| `test_ble_background_contract.py` + `test_ble_bond_reconnect` | `TEST-BLE-AGG-01..05` | Contrato refinado do alvo composto: dependências apontam para os artefatos `_bin` dos três testes BLE, a ordem state-machine/event-dispatch/store é preservada, cada binário executa uma vez, os dois contratos seguem ao fim e o alvo continua fora do agregado principal. O alvo não executa mais diretórios/nomes legados que colidiram com diretórios de objetos dos alvos BLE incrementais. |

A listagem mostra nome e tipo (`Keyboard`, `Headset`, `Mouse`, `Unknown`), em
ingles como todas as demais strings de terminal do firmware; nome ausente vira
`(unnamed)` e dois perifericos com o mesmo nome so sao distinguidos pelo
endereco. A navegacao usa Cima, Baixo, Enter e Escape. Mensagens de terminal
sao exatamente uma por classe: lista vazia, falha, timeout e cancelamento, para
scan, pareamento e conexao. O scan e assincrono e toda espera e bounded por
`advance_time`; nenhum modulo BLE puro importa ESP-IDF, FreeRTOS, LVGL, NVS ou
FATFS, e o log nunca recebe passkey ou material de chave.

`state_machine::connection_finished()` captures the background-attempt marker
before clearing in-flight flags; a background failure returns silently to
`idle`, without interactive results or an `owns_input()` dependency, leaving
the bounded retry/rearm cycle available.

### BLE scan serialization

`ble_mgr.cpp` mantém `host_synced` explícito: o callback de sync garante a
identidade local, infere e armazena uma única vez o `own_addr_type` real (com
fallback publico deterministico somente quando a inferencia falha) e só então
libera GAP. `ble_hs_util_ensure_addr` e `ble_hs_id_infer_auto` existem somente
nesse callback; scan e connect reutilizam `s_own_addr_type`. O dispatcher da
task aplica um único gate radio-ready a todos os comandos GAP (scan,
cancelamento, pair, connect, reconnect, disconnect, `conn_cancel`,
`PASSKEY_REPLY` e respostas de segurança); antes do sync cada comando é
rejeitado com evento terminal bounded/fail-closed, sem fila genérica pré-sync e
sem tocar NimBLE. STOP/lifecycle permanece executável nesse estado, e o gate é
resetado no inicio e no stop.

Callbacks GAP copiam snapshots bounded para filas separadas de reports e eventos
terminais; não esperam `s_dispatch_mutex` nem chamam dispatch/GAP. A task
`ble_mgr` processa primeiro os reports e depois a fila terminal, preservando
`DISC_COMPLETE` sob burst e mantendo todas as chamadas GAP fora do mutex.

`ble_mgr.cpp` serializa preempcao de discovery como `SCAN_CANCEL -> DISC_COMPLETE
-> SCAN_START`: enquanto o cancelamento GAP esta pendente, uma nova geracao nao
inicia scan; `DISC_COMPLETE` valida o token capturado e a task libera
explicitamente a proxima geracao. Se `ble_gap_disc` retornar `EALREADY`, o
adaptador tenta cancelar e consulta `ble_gap_disc_active()` antes de publicar o
termino de falha do token atual. Cancelamento de token stale e ignorado porque o
terminal da geracao anterior ja foi publicado; nenhum evento e emitido com token
obsoleto e a geracao ativa nao e afetada.
O caminho preserva observer de 10 s, bonds/RPA/`addr_type`, nomes persistidos,
tres tentativas, novo anuncio, bloqueio manual, filas bounded e callbacks.

Os contratos `test_ble_scan_contract.py` e `test_ble_runtime_regressions.py`
cobrem a inferencia segura de `own_addr_type` no sync (fora do helper de start),
a rejeicao terminal pre-sync sem GAP e a liberacao de uma unica geracao, alem dessa
ordem, do bloqueio durante cancelamento, `EALREADY` somente sem scan ativo,
terminal legitimo com token/generation atual e o fluxo interativo de anuncios
seguido de `DISC_COMPLETE`; `test_ble_background_contract.py` e
`test_ble_bond_name_contract.py` cobrem as janelas de 10 s, RPA/addr_type,
nomes/bonds, tres tentativas e bloqueio manual.

`test_ble_pre_sync_contract.py` cobre especificamente PAIR, CONNECT,
RECONNECT, scan/cancel, `PASSKEY_REPLY`, pair cancel e disconnect/`conn_cancel`
antes de `host_synced`: comandos são rejeitados terminalmente pelo gate central,
sem fila genérica e sem tocar GAP; sync libera uma única geração, e callbacks
stale/eventos terminais continuam bounded e fail-closed. Os contratos
`test_ble_scan_contract.py`, `test_ble_pre_sync_contract.py`,
`test_ble_auth_contract.py` e `test_ble_hid_contract.py` acompanham a
implementação simplificada e permanecem no agregado do Makefile. Executado
isoladamente por
`make -C tests/host/keymap test_ble_pre_sync_contract` e no alvo agregado
`make -C tests/host/keymap test`.

### Screenshot HTTP

### BLE authentication and HID follow-up

Delta de produção desta implementação: `ble_mgr.cpp` usa janelas NimBLE de
10 s, resolve RPA com `ble_gap_rpa_resolve` quando a identidade está disponível,
mantém tokens/gerações e agrega o nome sanitizado de ADV/SCAN_RSP no bond antes
de `save_bonds_to_nvs`. O observador de background percorre os bonds restaurados
em janelas bounded, começando pelo `last_connected`, sem iniciar novo pairing;
desconexão manual continua bloqueando o ciclo.

O scheduler background BLE mantém a janela periódica de 10 s também quando
`SCAN_START` não pode ser enfileirado, e só agenda reconnect após o término
confirmado do scan cancelado; falhas de cancelamento não iniciam conexão nem
entram em spin. A restauração de bonds retrya de forma bounded quando o snapshot
sofre contenção, e uma conexão normaliza a persistência para um único
`last_connected`, preservando o `addr_type`.

No término de um scan background preemptado manualmente, o callback também limpa
explicitamente o pending de reconnect e o dispositivo reservado antes de liberar
o marcador de preempção, impedindo que um término posterior reutilize um anúncio
antigo.

The authentication handoff preserves only the NimBLE IO actions (`DISP`,
`INPUT`, and `NUMCMP`) through the transient event and command rather than
inventing a confirmation action or inferring the action from a passkey. The UI
uses a bounded six-digit input only for `INPUT`; display and numeric comparison
challenges are accepted with explicit ENTER. NUMCMP carries its displayed
number separately from `numcmp_accept`; the number is never injected as a
passkey. Tokens, address type, connection handle, challenge action and
one-shot consumption are checked by `ble_mgr`; transient passkey buffers are
wiped on completion, cancellation, timeout, or failure and are not persisted
or logged. OOB and malformed/stale/duplicate replies fail closed, while the
actual authentication result remains NimBLE's decision.
GATT HID service discovery after authentication remains pending for a separate
bounded asynchronous phase; connection readiness is intentionally not delayed.
Fase 2 agora inicia em `ble_mgr.cpp` após a conexão promovida: descoberta
assíncrona do serviço HID 0x1812, características relevantes e até quatro
CCCDs, com contexto `conn_handle` + token/geração, deadline de 10 s e callbacks
stale-safe. Os callbacks GATT aceitam `BLE_HS_EDONE` com objeto NULL como
término nominal e serializam o contexto HID/dispatch com mutex curto; também o
poll de deadline usa o mesmo lock, mantendo falha fechada para demais erros.
Desconexão/stop invalidam a geração e publicam um evento adicional de
readiness/indisponibilidade sem atrasar ou invalidar CONNECTED. Não há leitura
de report map, notificações ou injeção de teclas.

| Arquivo | Simbolos/contrato | Papel |
| --- | --- | --- |
| `components/cyberdeck/src/apps/screenshot/screenshot_server.cpp` | `screenshot_server_init`, `screenshot_server_start`, `screenshot_server_stop`, `screenshot_server_set_display_port`, `screenshot_server_wifi_state`, `screenshot_server_close_normal_admission`, `screenshot_server_reopen_normal_admission`, `screenshot_server_normal_admission_closed`, `screenshot_frame_t`, `battery_handler`, `usb_audio_handler` | Servidor normal na porta 80, iniciado/parado por estado Wi-Fi. Serializa BMP RGB565; registra oito rotas (`/screenshot`, `/events.txt`, `/battery`, `/usb/audio`, `/control/challenge`, `/control/type`, `/control/terminal`, `/control/upload`) com rollback e `max_uri_handlers = 8`. A fase 1 do handoff publica o fence atômico, invalida o ACK anterior e para o listener; a fase 2 chama `screenshot_server_stop` e só publica o ACK após stop completo do canal de controle e ausência do worker e listener. `s_stop_failed` e `s_quarantined` bloqueiam reinício após falha. A restauração interna só levanta o fence sob o mutex do HTTP com ACK da fase 2, gate normal OPEN, sem grant/falha de persistência e com worker/listener ausentes; não inicia o servidor: o lifecycle deve iniciar o serviço e reenviar o estado Wi-Fi após retomar os owners. Rotas/serial/UI não podem chamar as APIs de fence. Teste estrutural `test_screenshot_lifecycle_contract.py`; não há teste host de socket/`httpd_stop` real nem ligação da restauração ao portal neste estágio. |
| `components/cyberdeck/include/platform/display/cyberdeck_display_port.h`, `components/cyberdeck/src/platform/display/cyberdeck_display_port.cpp` | `cyberdeck_display_capture`, `cyberdeck_display_release` | Adapter exclusivo de LVGL/BSP da porta de display do Screenshot; delega o snapshot a `cyberdeck_lvgl_dispatch::run` (lock/despacho pertencem ao dispatcher), copia o frame bounded e libera recursos. Nao adquire display lock proprio. |
| `components/cyberdeck/src/apps/screenshot/screenshot_bmp.cpp` | geracao de BMP | Converte framebuffer RGB565 em BMP 24-bit bottom-up com stride/padding. |
| `components/cyberdeck/include/platform/usb/cyberdeck_usb_audio_host.h`, `components/cyberdeck/src/platform/usb/cyberdeck_usb_audio_host.cpp` | `start`, `stop`, `get_snapshot`, `snapshot`, `audio_format`, `probe_descriptors`, `address_present`, `forget_device`, `playback_start`, `playback_write`, `playback_stop` | Serviço opcional `cyberdeck.usb_audio`: inicializa o BSP USB Host da USB-A e o `usb_host_uac` (cópia local) ; cliente USB passivo observa presença de dispositivo e lê descritores (bcdUSB, VID/PID, bcdADC, direção dos endpoints isócronos), enquanto o driver de classe fornece strings e formatos. Snapshot composto bounded (8 formatos, strings de 48 bytes). O worker consulta `usb_host_device_addr_list_fill` a cada ciclo porque a remoção não é anunciada a cliente sem handle aberto; ao perder o endereço ele fecha o stream e publica `waiting`. A reprodução abre stream PCM 16-bit e escreve com backpressure limitado (o decoder roda mais rápido que o relógio isócrono); escrita, abertura e fechamento são serializados por mutex. O TU depende de BSP ESP32-P4/USB Host/UAC/FreeRTOS e não linka no host, por isso é a **única** exceção allowlisted em `tools/coverage_scope_guard.py`, com autorização estreita do usuário em 07/11/2026 (TEST-COV-013/014). |
| `components/cyberdeck/include/platform/audio/cyberdeck_audio_presence.h`, `components/cyberdeck/src/platform/audio/cyberdeck_audio_presence.cpp` | `presence`, `sample`, `watch::reset`, `watch::update`, `k_confirm_samples`, `confirmed_usb`, `confirmed_jack` | Detector puro (sem ESP-IDF/LVGL) da presença de fone USB-A e P2: `unknown/absent/present`, `unknown` nunca equivale a ausente (leitura que falha não pausa), duas amostras consecutivas iguais confirmam uma mudança (contato intermitente do P2 não interrompe o áudio), `reset()` adota a leitura atual como referência sem reportar transição e as duas fontes são avaliadas na mesma amostra. Testado por `test_music_presence`. |
| `components/cyberdeck/src/platform/audio/cyberdeck_audio_output.cpp` | `install_usb_output`, `usb_output_hooks`, `start`, `write`, `stop`, `write_timing::route_lost`, `device_present` | Rota de saída com hooks injetáveis: dispositivo USB pronto assume a reprodução; se o stream não abrir, cai para o codec da placa. O volume do player (0-50) é aplicado ao fone: Feature Unit via
`uac_host_device_set_volume` quando suportada, senão atenuação Q15 do PCM. Quando o hook opcional `device_present` informa que o fone deixou o barramento, o frame falho **não** é reenviado ao codec: a rota é liberada e `write_timing::route_lost` pede a pausa do player. Sem o hook ou com o dispositivo presente, mantém o fallback histórico para o speaker. |
| `components/cyberdeck/src/platform/usb/cyberdeck_usb_audio_json.cpp` | `state_name`, `format_json` | Serializador JSON puro, sem alocação, com escaping de strings e falha fechada se o buffer for insuficiente; usado por `/usb/audio` e teste host. |
| `components/cyberdeck/include/platform/usb/cyberdeck_usb_audio_host.h` (presença), `components/cyberdeck/src/apps/music/cyberdeck_music_player.cpp` (`device_presence`, `set_audio_presence_probe`) | `playback_presence`, `playback_device_present`, `s_playback_lost`, `audio_presence_probe`, `route_watch` | Presença para a pausa automática: `playback_presence()` deriva presença do snapshot publicado (fone UAC de reprodução conta mesmo sem formatos utilizáveis; teclado/armazenamento não contam; `stopped/starting/error` = `unknown`). `playback_device_present()` combina a flag atômica `s_playback_lost` (levantada pelo callback do driver em `DISCONNECTED`) com `status == ready`, sem chamar a USB Host library na task do player. A sonda de dispositivo no player faz cache de 200 ms (o pino P2 é I2C) e o worker do player amostra a cada iteração, pausando em `reason=audio_route_change` / `reason=output_removed`. Testes host injetam a sonda via `set_audio_presence_probe`. |
| `components/m5stack_tab5/src/bsp_usb.c` | `bsp_usb_host_start`, `bsp_usb_host_stop`, `usb_lib_task` | BSP vendored do USB Host: alimenta a porta USB-A, instala/desinstala o driver e drena eventos até `ALL_FREE`; `ESP_ERR_TIMEOUT` de janela ociosa não é fatal; rollback de instalação e espera bounded no encerramento. |
| `main/idf_component.yml`, `sdkconfig.defaults`, `components/usb_host_uac/` | `espressif/usb_host_uac`, `CONFIG_USB_HOST_CONTROL_TRANSFER_MAX_SIZE` | Dependência UAC fixada em 1.5.0 e resolvida por `override_path` para a cópia local (correção do caminho de erro de `uac_host_device_open`); limite de 1024 bytes para o descritor de configuração (o padrão de 256 falha `CHECK_SHORT_CONFIG_DESC` em headsets). |
| `tests/host/keymap/test_usb_audio_host.cpp`, `test_usb_audio_host_contract.py` | formatter e wiring USB/UAC | Testa escaping, payload e limites do serializador; contrato estrutural fixa dependência local, USB-A, lifecycle opcional, descoberta TX sem identidade fixa, endpoint LAN baseado em cache, detecção de remoção sem stream aberto, fechamento do handle fora do callback e correção do caminho de erro do driver. `test_coverage_scope_guard.py` (TEST-COV-013/014) garante que `cyberdeck_usb_audio_host.cpp` seja a única exceção allowlisted em `platform/usb/` e rejeita allowlistar o serializador puro, que permanece coberto no host. |
| `components/cyberdeck/include/platform/sensors/cyberdeck_battery_json.h`, `components/cyberdeck/src/platform/sensors/cyberdeck_battery_json.cpp` | `kMaxJsonBytes`, `struct view`, `format_json` | Formatter puro e sem alocacao do corpo de `GET /battery`: ordem fixa (`schema`=1, `state`, `charge`, `available`, `bus_voltage_mv`, `current_ma`, `percentage`, `protection_enabled`, `protection_active`, `charger_enabled`, `sampled_at_us`, `sampled_age_ms`, `fw_version`, `uptime_s`), `null` para valor desconhecido, `state`/`charge` `unavailable` quando o snapshot falha, inteiros com suporte a int64 e `fw_version` escapada/truncada com falha fechada (retorno -1, buffer vazio) acima de `kMaxJsonBytes` (384). Nao usa ESP-IDF, FreeRTOS, I2C, NVS, LVGL ou display lock. |

O endpoint serializa requisicoes, captura pelo adapter de display (o
`cyberdeck_lvgl_dispatch` adquire o display lock somente durante o snapshot) e
aceita apenas peers locais: loopback, 10/8, link-local, ULA, IPv6 local e
IPv4-mapped em IPv6.

O mesmo servidor registra `GET /events.txt` (projecao textual bounded) e o
`GET /battery` read-only (`application/json` + `Cache-Control: no-store`) por
tabela com rollback (`httpd_stop` se um registro falhar) e
`max_uri_handlers` igual ao numero de rotas da tabela. O handler de bateria consome
`battery_protection_get_cached_policy_snapshot` e
`battery_protection_get_cached_policy_sampled_at_us` (mutex de snapshot
separado do mutex de politica), nunca amostra o INA226, nunca adquire o display
lock e nunca escreve; ele fica definido depois de `stop_server()` para nao
alterar o bloco que `test_event_projection_contract.py` extrai de
`events_handler` a `start_server`.

### Ponte manual USB Serial-JTAG NDJSON (REQ-002/003/005/006/007/008/009)

`tests/host/keymap/test_display_lock_contract.py` (TEST-DISPLAY-LOCK-01..05)
is the host structural contract for fail-closed display-lock acquisition during
boot, dispatching the `screen.dump` snapshot through the shared
`cyberdeck_lvgl_dispatch::run` with a bounded admission semaphore and completion
wait, explicit `queued`/`running`/`detached` state with a single owner for the
admission release (cancel/detach instead of the old generation/rearm handshake),
and using persistent scratch/stride
serialization without a packed-frame copy. TEST-DISPLAY-LOCK-06..08 additionally
pin the shared dispatcher callback shape (claim before payload read, early return
before finish/release on a failed claim, a single conditional admission release,
no payload globals) and the documented 3250 ms budget. It also checks that
`ui.dump`
traverses LVGL only in its locked branch and `serial_brg` keeps at least a
16384-byte stack (raised from 8192 because it also dispatches recovery
transitions: a ~2 KB `state` copy plus NVS commit, journal formatting and a
multi-argument `ESP_LOGI` overflowed the old stack in `sys.safe_mode.clear`);
it is directed by `test_display_lock_contract` in the host Makefile.

| Arquivo | Simbolos/contrato | Papel |
| --- | --- | --- |
  | `components/cyberdeck/include/apps/serial/cyberdeck_serial_bridge.h` | `cyberdeck_serial::k_max_ndjson_line=4096`, `k_max_rid_len=64`, `k_screen_chunk_bytes=1024`, `k_fs_write_max_bytes=2048`, `dispatch_error` (inclui `screen_off`, aditivo no fim), `k_screen_off_detail`, `ui_command_needs_screen_on`, `screen_status_result`, `screen_wake_should_turn_on`, `screen_wake_result`, `request/response/dispatch_result`, `SysInfo/WifiNet`, `LineAssembler`, `crc32/screen_bmp_size/screen_chunk_bounds/screen_dump_init[_strided]/screen_dump_*`, `sys_info_* / wifi_scan_* / handle_* / dispatch_one / build_envelope`, `bridge_start`/`bridge_stop` (`#ifdef ESP_PLATFORM`) | Contrato NDJSON bounded e lifecycle da task `serial_brg`: start aguarda prontidão, stop solicita saída e faz join bounded sem desmontar driver, hook global ou sincronização compartilhada. `screen_dump_init_strided` aceita stride e tamanho do frame-fonte, eliminando a necessidade de compactar a cópia RGB565. `sys.info` acrescenta heap interno/DMA/PSRAM, inclusive maior bloco interno e DMA; campos são opcionais ao decodificar respostas para compatibilidade. `fs.write` seguro com path confinado, 2048 decoded, Base64 canonico, commit por temp unico no mesmo diretorio, criado com O_CREAT|O_EXCL e removido apenas apos create bem-sucedido, +rename (replace atomico no host; no-clobber no ESP/FATFS) e NDJSON errors. Header puro (sem `esp_err.h`). |
| `components/cyberdeck/include/apps/serial/cyberdeck_serial_keyboard.h`, `components/cyberdeck/src/apps/serial/cyberdeck_serial_keyboard.cpp`, `components/cyberdeck/include/platform/display/cyberdeck_keyboard_token.h` | | `components/cyberdeck/include/apps/control/cyberdeck_control_input.h`, `components/cyberdeck/src/apps/control/cyberdeck_control_input.cpp` | `cyberdeck_control_input::inject` | Injeção do worker HTTP (`ctl_input`) com token/resultado por evento: sessão `cyberdeck_serial_keyboard::session` **própria** do control server (nunca o singleton serial), `delivered` libera, `cancelled`/`denied_fenced`/`invalid` viram falha tipada sem reenvio, `timeout` retém o token no backlog bounded (8) e falha o segmento (worker para preservando o prefixo), backlog cheio nega antes de injetar; 202 continua apenas enfileirado, 409/429 e limites intactos. |
`cyberdeck_serial_keyboard::session`, `gateway`, `status`; D1-08 | Ingest serial com token/resultado por evento: cada segmento submete via token, espera com deadline e libera em TODO terminal (delivered/cancelled/denied_fenced); rejected_fenced/invalid/unavailable falham antes do enqueue; timeout NUNCA libera o token pendente e é retido num backlog bounded (8) cujo reaper só libera resultado final sem bloquear, falhando fechado (`unavailable`) quando cheio. Segmentação para no primeiro erro preservando o prefixo já entregue, sem reenvio. O bridge serial usa uma sessão app-lifetime (`static session` devolvida por referência, backlog/reaper persistentes) e mapeia rejected_fenced/cancelado para `dispatch_error::fenced`, `unavailable`/`invalid`/timeout para `internal`, nunca `ok:true` — inclusive em `ui.escape`; o gateway devolve `submit_result` tipado (fenced só para rejected_fenced) e `type_text` não adiciona Enter extra para `\n` final; a API C `cyberdeck_keyboard_submit_token`/`wait_token`/`release_token` (header C++ privado) liga ao dispatcher D1. HTTP/control permanecem no caminho legado e `k_arm_allowed=false`. |
| `components/cyberdeck/src/apps/serial/cyberdeck_serial_bridge.cpp` | parser JSON proprio (`parse_value` classifica e decodifica cada valor numa unica passada: string vira `kind::string` com `s` decodificado e `raw` literal com aspas), dispatch, sessao BMP/CRC, LineAssembler; `ui.dump` emite `text_truncated:true` por nó somente quando texto label/textarea supera 120 bytes, preserva UTF-8 e mantém o `truncated` top-level e limites de 64 nós/3500 bytes; `term.dump` reutiliza a API textual bounded da UI, com JSON escaping e envelope <=3500; guarda de protecao de tela (TEST-SCREEN-GUARD-001..013): no inicio de `device_exec` `ui_command_needs_screen_on(req.type) && screen_off_is_active()` recusa com `dispatch_error::screen_off`/`k_screen_off_detail` antes de qualquer hit-test, injecao de teclado ou captura (ui.click, ui.tap, ui.type, ui.clear, ui.dump, term.dump, screen.shot, screen.dump); `screen.status` responde `screen_status_result(screen_off_is_active())` e `screen.wake` chama `screen_off_turn_on()` somente sob `screen_wake_should_turn_on()`, retornando `screen_wake_result()`; ambos tomam `bsp_display_lock` (`cyberdeck_lvgl_dispatch::k_display_lock_timeout_ms`) em volta da leitura e da acao — `s_active`/troca de tela ativa pertencem a task do LVGL (timer de inatividade) — compoem a resposta apos o unlock e respondem `dispatch_error::internal` "display busy" se o lock expirar; comandos que mudam a protecao (`screen on|off|timeout`) seguem exclusivos do shell via `ui.type`; `fs.write` (campos `path/data_b64/size` no `k_request_fields`, tipo conhecido `fs.write`, validacao rid/type/path/data_b64/size, path safety traversal/symlink/directory/parent, 2048, Base64 strict canonico `b64_decode_canonical`, temp unico `.fswrite.<sequencia>.tmp` no mesmo diretorio, criado com O_CREAT|O_EXCL e removido apenas apos create bem-sucedido, +rename sem unlink do destino, CRC; no ESP exige `O_NOFOLLOW` e limita `/sdcard` ao VFS FATFS sem symlink/openat, valida parents e o descriptor temporario, rejeita overwrite existente porque nao ha garantia de replace atomico, e preserva o destino em falha de rename; no host a raiz logica `/sdcard` e reancorada em sandbox `/tmp/cyberdeck5_sd` via `CYBERDECK_SD_ROOT`); `sys.info` reporta heap total, interno, DMA e PSRAM, incluindo maior bloco livre interno/DMA; device: task `serial_brg` com handle real, handshake de prontidao, stop cooperativo/join bounded e estado fail-safe, driver USB Serial-JTAG, `esp_log_set_vprintf` com mutex, hooks UI/wifi/screen/fs | Dispatch NDJSON sem alocacao >4096, validacao UTF-8/rid/type, `screen.dump` byte-identical em chunks 1024 com CRC IEEE e flag `end`, feeder tolerante a logs/fragmentacao, `sys.info`/`wifi` e `term.dump`; `fs.write` com validacao completa, commit seguro e erros tipados `invalid_path`/`invalid_payload`/`io_error`. `screen.dump` captura com scratch reutilizável (`capture_screen` zera os metadados e entrega `capture_screen_on_lvgl` a `cyberdeck_lvgl_dispatch::run`); a serialização direta por stride ocorre depois do unlock, sem cópia packed. Autocontido em relacao a `screenshot_bmp_*` fora de `ESP_PLATFORM`: os tres testes que nao linkam `screenshot_bmp.cpp` nao veem undefined de funcoes externas (stride/size/header/conv sao espelhados localmente com formulas identicas). |
| `tools/cyberdeck_cli.py` | `CyberdeckSession`, `open_session/connect`, `exchange`, comandos `ping/sys.info/wifi.status/wifi.scan/ui.click/ui.tap/ui.type/ui.dump/term.dump/ui.clear/screen.shot/screen.dump/screen.status/screen.wake/fs.write`, `build_request` com `--data/--data-b64/--input/--stdin/--size/stdin`, `validate_fs_write_path`, `decode_b64_canonical`, `read_fs_write_input`, `FS_WRITE_MAX_BYTES=2048`, encoding Base64 canonico | Cliente NDJSON host: correlacao por `rid` (sem campo `action`), descarte de logs/frames nao-JSON, `term.dump` como resposta unica com snapshot textual bounded, validacao de dump (contiguidade, Base64 canonico, `size`/`chunks`/`crc32` do `start`); `fs.write` com CLI seguro (build_request, input/stdin, 2048, strict canonical, recusa eager de path invalido); pyserial opcional com mensagem clara. |
| `components/cyberdeck/src/apps/serial/cyberdeck_serial_bridge.cpp` | O helper de truncamento UTF-8 de `term.dump` pertence ao bloco `ESP_PLATFORM`, pois somente o caminho do dispositivo o utiliza. |
| `main/app_main.cpp` | `cyberdeck_serial::bridge_start()` | Inicia a ponte ao fim do boot, apos `wifi_mgr_start()`; falha loga aviso sem abortar o boot (ordem do `test_boot_sequence.py` preservada). |
| `components/cyberdeck/CMakeLists.txt` | SRCS + REQUIRES `esp_driver_usb_serial_jtag`, `esp_app_format`, `esp_timer`, `esp_system` | Composicao do componente. |

`screen.dump` mantém um scratch RGB565 persistente em PSRAM com capacidade de
720x1280 (dimensões BSP); sua alocação ocorre antes do lock e o descriptor é
inicializado sob lock. `capture_screen` zera `s_snapshot_result`,
`s_snapshot_width` e `s_snapshot_height` antes de entregar
`capture_screen_on_lvgl` ao `cyberdeck_lvgl_dispatch::run(..., 2000)`: o
snapshot só executa na thread LVGL e a admissão do dispatcher (semáforo binário
de dono único, token monotônico na máquina de estados host-testável) garante que
um callback tardio não altere a captura nova. O próprio dispatcher possui a
admissão: `cancel`/`finish`/detach têm um único dono por transição, o timeout
cancela somente trabalho QUEUED (RUNNING é detachado) e o slot só é rearmado
depois do `finish` do callback detachado, então a escrita tardia de metadados
acontece antes do callback novo, que é o último escritor do valor. O budget de
2000 ms é compartilhado entre admissão e conclusão (mais o display lock de
1000 ms e `k_detach_grace_ms`). O serializer lê o stride do
snapshot sem alocar uma cópia RGB565 compacta e serializa as linhas BMP
bottom-up, conforme `biHeight` positivo. O primeiro chunk é obtido e
validado antes do frame `start`; falha no índice 0 ou cancelamento após obter
chunk 0 e antes do `start` produz somente erro explícito, sem anunciar início
de sucesso. Falha/cancelamento durante chunks envia erro e
não emite evento `end` de sucesso. O BMP, os chunks, CRC e protocolo permanecem
inalterados. Esta redução de alocações não estabelece uma cobertura host da
thread LVGL real nem garantia sobre scanout. `test_serial_screen_dump` usa
oracle independente orientado pela spec e verifica `biHeight > 0` e pixels
sentinela nas primeiras/últimas linhas com altura ímpar e stride-fonte padded,
além de rejeitar stride/fonte insuficientes;
`test_display_lock_contract.py` fixa a pré-validação do primeiro chunk, a checagem
de cancelamento antes do `start` e os retornos sem frame `start` nesses ramos.

Os quatro alvos `test_serial_*` + `test_fs_write_*` do `tests/host/keymap/Makefile` cobrem a
camada host-testavel: `screen_bmp_size` tem paridade com
`screenshot_bmp_calc_size`; `crc32` IEEE `0xEDB88320`; chunks sem
gaps/sobreposicao com `is_last` no fim e reconstituicao byte-identical ao
BMP da `screenshot_bmp` pura; `LineAssembler` entrega 5 linhas do stream
intercalado e descarta linha >4096 sem ficar presa entre feeds; `fs.write` cobre protocolo rid/type/path/data_b64/size, limite 2048, path safety, strict canonical base64, atomic unique-temp/O_EXCL+rename e CRC response. A parte
device exclusiva de `#ifdef ESP_PLATFORM` (task/driver/LVGL/Wi-Fi real) nao
e coberta pelos testes host: validar com `idf.py build` e o roteiro
`tests/manual/serial-bridge-validation.pt-BR.md`.

### Input, sensores e logging

| Arquivo | Simbolos/contrato | Papel |
| --- | --- | --- |
| `components/cyberdeck/src/platform/input/tab5_keyboard.cpp` | `tab5_keyboard_init`, `emit_event`, callback e task | Driver I2C Character do Tab5; entrega eventos fora da stack da task. Alias restrito: apenas o token exato `"tab"` e convertido no byte Tab antes do callback; `"space"` e demais tokens `TAB5_KEY_CHAR` continuam entregues crus como antes. |
| `components/cyberdeck/src/platform/input/tab5_keyboard_event.cpp` | `tab5_char_event_parse` | Parser puro; `REG_CHAR_EVENT_LEN` inclui modificador. |
| `components/cyberdeck/src/platform/input/tab5_keyboard_keys.cpp` | `tab5_keymap_lookup`, `s_keymap` | Conversao dos codigos LVGL/Tab5 para eventos da UI; inclui bytes de controle e variantes nomeadas do firmware (entre elas `"tab"` -> `'\t'`). |
| `components/cyberdeck/Kconfig`, `components/cyberdeck/src/platform/logging/event_log.cpp`, `components/cyberdeck/include/platform/logging/event_log_recent.h` | `CYBERDECK_LOG_LINES`, `event_log_init`, `event_log_write`, `event_log_latest`, `rebuild_state`, `insert_recent`, `write_record` | Configura em build-time 1..64 linhas do comando `log` (default 20); o override da sessão pode solicitar até 64. O anel recente mantém capacidade máxima fixa de 64, sem copiar registros para a stack, e a saída seleciona somente a janela solicitada em ordem cronológica. A reconstrução preserva sequência, próximo slot e janela persistida a partir dos registros válidos; cada slot é persistido com `fflush` + `fsync` antes de avançar o estado. A saída converte o epoch UTC para o GMT-3 fixo do header sem depender de `TZ` e usa uptime quando o relógio é inválido; I/O permanece na task do log. Fence de SD (NEG-OWNER-02/GRANT-06): `ensure_sd_mounted` recusa montar e `text_sd_access_fenced()` (mesma consulta a `cyberdeck_sd_io::global_fenced()`, com recheck após a admissão) faz `event_log_text_size` devolver 0 e `event_log_text_read` devolver `ESP_ERR_INVALID_STATE` antes de `stat`/`fopen`; em OPEN sem fence a projeção continua servindo tamanho e bytes. `event_log_quiesce` (NEG-STATE-04, base do ACTIVATING) marca CLOSING, pede stop aos workers, espera `s_active_ops==0` e a conclusão de `event_log`/`event_text` (que fazem flush+fsync+fclose antes de sinalizar) e só então publica CLOSED; timeout devolve `ESP_ERR_TIMEOUT` sem publicar CLOSED. A ativação do portal ainda precisa chamar `quiesce` antes de `issue_portal_grant` — wiring fora deste módulo. |
| `tests/host/keymap/test_event_log_contract.py`, `tests/host/keymap/test_event_log_config_contract.py` | contratos estruturais do event log | Testes host focados (sem link ESP-IDF) para layout/checksum de 256 B, recuperação bounded de slots válidos, janela recente de 20 registros com sequência/slot wrap, capacidade máxima estrutural de 64, ordem `fflush`/`fsync` antes do avanço, formatação UTC em GMT-3, Kconfig default 20/faixa 1..64 e solicitação configurável pelo comando `log`. Executados isoladamente pelos alvos `test_event_log_contract` e `test_event_log_config_contract`, e também pelo agregado `make -C tests/host/keymap test`. |
| `components/cyberdeck/src/platform/logging/event_log_recent.cpp` | `event_log_recent_indices` | Selecao pura dos indices recentes sem copiar todos os registros na stack. |
| `components/cyberdeck/src/platform/sensors/imu_reader.cpp` | `imu_reader_start`, `imu_reader_stop`, `sensor_handle_t`, `bsp_sensor_init` | Inicializacao do BMI270 via Sensor Hub; `sensor_handle_t` e o handle obrigatorio usado por `bsp_sensor_init`; amostra inicial limitada por timeout, aplicacao da orientacao antes da UI e leitura posterior para rotacao. O semaforo da primeira amostra e estatico para que callback tardio nao use memoria liberada; handler, sensor e timer possuem teardown explicito para init parcial. As chamadas LVGL de startup exigem o lock adquirido pelo compositor (`app_main` usa espera bounded e falha fechado), enquanto o callback do sensor publica somente estado atomico/semaforo; o timer aplica a rotacao no contexto LVGL. O contrato proibe somente a leitura direta `imu_acquire_acce(`, preservando o fluxo do Sensor Hub. |
| `components/cyberdeck/src/platform/sensors/orientation.cpp` | `orientation_from_accel`, `orientation_update` | Conversao da aceleracao em rotacao e debounce da orientacao posterior. |
| `components/cyberdeck/src/platform/sensors/battery_status.cpp`, `components/cyberdeck/include/platform/sensors/battery_status.h` | `percentage_from_bus_voltage_mv`, `current_ma_from_raw`, `ocv_from_terminal_mv`, `current_lsb_microamp`, `equivalent_series_mohm`, `classify_current_ma`, `classify_sample` | Logica pura recebe `bus_voltage_mv`, satura a janela validada `6000..8100` mV em `0..100` (teto = tensao de repouso medida apos o corte em 8200 mV, ancoras de 8106/8116 mV; `100 %` significa a carga maxima desta politica, nao pack pleno) e classifica corrente positiva como descarregando, negativa como carregando e zero/indeterminada como neutral; ausencia so ocorre com presenca explicita e leitura invalida fica indisponivel sem fabricar percentual. `current_ma_from_raw` aplica a escala aprovada de 300 uA/LSB (3/10 mA por contagem, truncada para zero e elevada a +/-1 mA) e `ocv_from_terminal_mv` compensa a tensao terminal pela resistencia serie medida de 330 mOhm (somente com |I| <= 500 mA) e satura em `6000..8100` mV. |
| `components/cyberdeck/src/platform/sensors/ina226_reader.cpp`, `components/cyberdeck/include/platform/sensors/ina226_reader.h` | `ina226_reader_start`, `ina226_reader_get_snapshot` | Reader INA226 no barramento BSP e endereco I2C `0x41`: registra de tensao `0x02` convertido em mV, configuracao `0x4527`, calibracao `0x0D55`, identificacao, tarefa dedicada a cada 1 s e snapshot protegido por mutex; falhas de leitura apos startup sao publicadas como indisponiveis. Nao usa `CHG_EN`, `CHG_STAT`, NVS ou politica de protecao; o startup e nao fatal. |
| `components/cyberdeck/src/platform/sensors/cyberdeck_battery_protection.cpp`, `components/cyberdeck/include/platform/sensors/cyberdeck_battery_protection.h` | `decode_chg_stat`, `state::observe`, `state::snapshot`, `state::last_safe_snapshot`, `state::set_protection_enabled`, `charger_enabled`, `current_uncertainty_ma`, `external_voltage_mv`, `absent_voltage_mv`, `state_vote_count`, `no_source_vote_count`, `protection_enter_voltage_mv`, `protection_exit_percentage`, `default_protection_enabled` | Politica pura host-testavel: estados battery/external/charging/absent/unknown, threshold corrente ±15 mA, external >=7900 mV, absent >=8330 mV com 5 votos, e tensao abaixo de 6000 mV tratada como ausencia, todos com 5 votos; `classify_state` preserva CHG_STAT e corrente como evidências da classificação usada pela política de proteção/CHG_EN. O corte atua com estado charging e tensao terminal >=8200 mV, sem depender do percentual. O latch permanece ativo ate o SoC estimado <=90 (na primeira amostra, sem votos e fora de charging), 5 amostras consecutivas sem fonte externa (estado confirmado `battery`/`absent`; qualquer outro estado zera o contador) ou a opcao ser desligada; nao existe mais release por `state != charging`. Opcao enabled persistida no NVS (default true), falhas nao desligam CHG_EN nem perdem ultimo estado seguro. O snapshot publica o sinal `charge` decodificado e o percentual e o SoC estimado pelo modulo puro `cyberdeck_battery_soc` alimentado com `elapsed_ms`. Leitura INA valida atualiza tensao/corrente/disponibilidade mesmo com `CHG_STAT` invalido; leitura INA invalida preserva o estado seguro para a protecao, mas publica `available=false` para ocultar a UI ate uma nova leitura valida. Ausencia/presenca e resolvida antes do sinal do carregador e da corrente. Nao usa ESP-IDF, FreeRTOS, I2C, NVS, LVGL ou BSP. |
| `components/cyberdeck/src/platform/sensors/battery_protection.cpp`, `components/cyberdeck/include/platform/sensors/battery_protection.h` | `battery_protection_init`, `battery_protection_start`, `battery_protection_get_snapshot`, `battery_protection_get_policy_snapshot`, `battery_protection_get_cached_policy_snapshot`, `battery_protection_get_cached_policy_sampled_at_us`, `battery_protection_set_enabled`, `battery_protection_get_hardware_diagnostics` | REQ-CHG-QC-01 / AC-CHG-QC-01..04 / TEST-CHG-QC-01..07: adaptador battery no Expander B; I2C app-level serializado pelo `cyberdeck_expander_broker::lease` compartilhado com poweroff e com `bsp_feature_enable(BSP_FEATURE_WIFI/USB)`. Setup mantém ordem P5/P7 e falha fechada, e o lease da transação de setup **termina antes** de `write_chg_enable(true)` (mutex não recursivo: a reaquisição aninhada daria EBUSY→ESP_ERR_TIMEOUT e deixaria CHG_EN no preload 0). `write_chg_enable()` é a única autoridade do cache de nível confirmado (`s_last_applied_charger_state`, inicial `false` = preload P7=0) e só o atualiza após escrita bem-sucedida, então falha de escrita é re-tentada no próximo sample. Diagnóstico lê sequencialmente 0x03/0x05/0x07 sob lease bounded, nunca 0x13 e nunca 0x0F por handle raw; CHG_STAT continua amostrado como entrada pelo driver (0x0F input status). Dados raw por endereço 0x44. 0x05 é latch, não tensão do pad; 0x0F informa LOW para saídas. Falha em qualquer registro torna o grupo raw indisponível; propriedades CHG_QC_EN / CHG_EN são latch, não nível físico de pad. A relação com o HTTP é: `screenshot_server.cpp` (`battery_handler`) lê `battery_protection_get_cached_policy_snapshot` e `battery_protection_get_cached_policy_sampled_at_us` (mutex de snapshot, nunca aninhado com o mutex de política), preenche `cyberdeck_battery_json::view` com `fw_version` de `esp_app_get_description()` e `uptime_s` de `esp_timer_get_time()`, e serializa com `cyberdeck_battery_json::format_json` no corpo único de `GET /battery`. |
| `components/cyberdeck/src/platform/sensors/cyberdeck_expander_device.cpp`, `components/cyberdeck/include/platform/sensors/cyberdeck_expander_device.h`, `components/cyberdeck/include/platform/sensors/cyberdeck_expander_broker.h` | `cyberdeck_expander_device_init`, `cyberdeck_expander_device_handle`, `cyberdeck_expander_raw_handle`, `cyberdeck_expander_broker::lease` | Obtém o **handle único** de driver do PI4IOE5V6408 em 0x44 via `bsp_io_expander1_init()` e nunca chama `esp_io_expander_new_i2c_pi4ioe5v6408` diretamente: cada criação de handle executa `reset()` (0xFF em `PI4IOE_REG_CHIP_RESET`), um reset físico que zera direção/latch/Hi-Z e devolve CHG_STAT/CHG_QC_EN/CHG_EN/WIFI_EN ao default. Como o BSP é o dono do singleton, o boot tem no máximo um reset, mesmo quando `bsp_feature_enable` roda depois. `s_raw_handle` é criado com `i2c_master_bus_add_device` (não reseta o chip) apenas para leituras de 0x03/0x05/0x07. Broker timed mutex fornece leases bounded compartilhadas por battery, poweroff e feature-en. O TU é dependente de ESP-IDF/BSP (`esp_io_expander`, `i2c_master`, `bsp_io_expander1_init`), sem build host, e por isso está na allowlist explícita do `tools/coverage_scope_guard.py` (TEST-COV-001 revisa a lista); o lease é exercitado por `test_expander_broker.cpp` e o single-handle por `test_battery_protection_contract.py`. |
| `battery_protection.cpp` + `ina226_reader.cpp` + `cyberdeck_shell_session.cpp` | `battery_protection_get_hardware_diagnostics`, `ina226_reader_get_raw_diagnostics`, `battery protection status` | REQ-I2C-DIAG-RO: consulta raw read-only sequencial de 0x03/0x05/0x07 no expander, sem 0x13, sem 0x0F por handle raw e sem nenhuma escrita; todo valor tem origem 0x44 e estados/semântica de registradores explícitos. IDF registo em sequência, não snapshot atômico. Campo raw inteiro fica indisponível se qualquer read falhar. Latch e input status são identificados sem alegar tensão de pad. |
| `components/m5stack_tab5/src/bsp_feature_en.cpp`, `components/m5stack_tab5/CMakeLists.txt` | `bsp_feature_enable` (`BSP_FEATURE_WIFI`, `BSP_FEATURE_USB`) | Casos de expander B adquirem `cyberdeck_expander_broker::lease` (250 ms) antes de qualquer escrita, então WIFI_EN/USB_EN são serializados com battery e poweroff sobre o mesmo handle/cache do driver. Arquivo é C++ (era `bsp_feature_en.c`) por causa do mutex C++; o CMake expõe `${CMAKE_CURRENT_LIST_DIR}/../cyberdeck/include` como `PRIV_INCLUDE_DIRS` (include path, não dependência de componente, que criaria ciclo pois cyberdeck requer este BSP). Lease indisponível retorna `ESP_ERR_TIMEOUT` (fail-closed, sem escrita). |
| `components/cyberdeck/src/platform/display/cyberdeck_ui.cpp` | `battery_indicator_symbol`, `refresh_battery_status`, `refresh_ble_status`, `process_battery_protection`, `execute_line` (battery protection on/off/status), timer LVGL 1 s | Mantem a grade direta 30/40/30, Bluetooth antes do Wi-Fi antes da bateria dentro da celula direita e tres labels no grupo da bateria. O timer atualiza snapshot/presentacao; `battery protection status` consulta os diagnósticos raw read-only. |
| `components/cyberdeck/src/platform/display/cyberdeck_ui.cpp` | `execute_line`, `local_key`, `process_ble_events`, `refresh_ble_status`, `on_ble_event`, `get_rendered_output`, `render_terminal`, `sync_ble_transient_block`, `ble_restore_background_bonds_once`, `ble_background_maybe_reconnect`, `ble_background_on_scan_result`, `ble_background_on_scan_finished`, `ble_background_note_advertisement`, `ble_background_address_known` | Integra a UI BLE sem chamadas diretas à stack: comandos `bluetooth search/paired`, teclas Up/Down/Enter/Escape, fila bounded de eventos e observer `ble_mgr`; `cyberdeck_ble::device_list` agrega snapshots de scan e `cyberdeck_ble::state_machine` permanece a fonte da seleção/estado. Todas as ações atravessam `ble_mgr_enqueue_cmd`, deadlines são avançados no timer LVGL sem chamadas de stack e as teclas consultam `owns_input()` sem flag sombra. Enquanto results/paired possuem entrada, a lista fica em bloco transitório fora de `s_output` e é renderizada dinamicamente a cada repaint, mantendo o marcador `> ` sincronizado com a seleção; a última representação é consolidada uma única vez ao sair desse fluxo. Durante `pairing`, `auth`, `connecting` e `connected`, `status_line()` bounded é renderizada no terminal sem ser anexada ao histórico; somente `auth` acrescenta o prompt de entrada com máscara. O prompt local `/$` continua suprimido durante ownership e reaparece depois, sem alterar Wi-Fi, shell, SSH ou tokens tardios. `process_ble_events` (100 ms) aplica `refresh_ble_status()` apos `advance_time`, antes do bloco `changed`, de modo que `BLE_MGR_EVT_CONNECTED`/`DISCONNECTED` atravessam a fila e atualizam o header sem gating de ownership. No mesmo tick, o observador background restaura bonds NVS uma unica vez (`ble_bonds_copy`, somente `last_connected` arma a primeira reconexao), inicia scan background apos perda espontanea quando `background_reconnect_armed()` e ocioso, consome no maximo 3 `reconnect` por ciclo de anuncio via `schedule_reconnect`/`consume_background_attempt` somente para bonds conhecidos conectaveis, aguarda novo anuncio apos esgotar (`reset_background_cycle`), ignora relatorios background na lista interativa e mantem desconexao manual bloqueada ate Enter em `paired`/`results`; `bluetooth paired` re-semeia a lista via `ble_bonds_copy` sem tocar na stack. |

| `components/cyberdeck/src/platform/sensors/cyberdeck_battery_soc.cpp`, `components/cyberdeck/include/platform/sensors/cyberdeck_battery_soc.h` | `pack_capacity_mah`, `max_elapsed_ms`, `reanchor_quiet_ms`, `reanchor_current_tolerance_ma`, `max_slew_percentage_points`, `state::observe`, `state::current`, `struct input`, `struct reading` | REQ-BAT-011: estimador puro de estado de carga por contagem de carga (int64 em 1e-4 % com resto transportado) ancorado em OCV. `pack_capacity_mah = 2000`; `observe(input{valid,present,charging,bus_voltage_mv,current_ma,elapsed_ms}) -> {seeded,percentage}`; seed na primeira amostra valida via `ocv_from_terminal_mv`; `elapsed_ms == 0` e neutro (reobservacao do mesmo instante: nao integra, nao altera a quietude, nao reancora) e `> 60000` e lacuna real (nao integra/reancora e zera a janela acumulada, para a lacuna nao costurar os 60 s); `valid=false` mantem e `present=false` reinicia; reancoragem uma vez por episodio de repouso: 60000 ms continuos com |I| <= 15 mA sem carregar e com bateria presente, seguidos de `anchor_confirmations = 3` amostras consecutivas com o mesmo alvo OCV (interrupcao ou alvo diferente reinicia); o valor ancorado e gravado no centro do bin (`target*10000 + 5000`) para a integracao nao trocar o ponto exibido; clamp 0..100 e slew maximo de 1 ponto por amostra. Sem ESP-IDF, FreeRTOS, I2C, NVS, LVGL ou BSP. |
| `tests/host/keymap/contracts/cyberdeck_battery_soc.h`, `tests/host/keymap/test_battery_soc.cpp` | contrato espelho + vetores da matriz | TEST-SOC-01..18 e a metade de SoC do TEST-SOC-26: seed por OCV (8060/-251 -> 7978 mV -> 94; 8191/-251 satura em 100), janela de compensacao de 500 mA, integracao por sinal, resto transportado (15 e 49), janela de `elapsed_ms`, slew na reancoragem, bloqueios de quietude, hold/reset, saturacao e replay medido. TEST-SOC-37 pina as ancoras de repouso medidas pos-corte (8103/8106/8112/8116 mV) no plato de 100 % por dez minutos a 1 Hz; TEST-SOC-38 exige que o estimulo de oscilacao atravesse de fato a fronteira 94/95 (7994/7995 mV); TEST-SOC-39 limita a 1 ponto o movimento do plato em dez minutos de repouso (final 100, sem voltar ao 94 <-> 98); TEST-SOC-40 prova que o headroom do teto e exatamente meio ponto e que o plato nao congela (37 passos de 16 mA/60 s em 100, o 38o em 99). `test_battery_protection.cpp` acrescenta TEST-SOC-36 (a amostra e classificada antes de o estimador consumi-la, entao a evidencia de carga do proprio sample reinicia a janela de quietude) e a extensao do TEST-SOC-17 (reset por ausencia publica 0 % sem semear a estimativa e nao libera o latch). `pack_capacity_mah` e pinada por `static_assert`. |
| `tests/host/keymap/test_battery_soc_contract.py` | contrato estrutural do modulo | TEST-SOC-33/35: pureza (sem ESP-IDF/FreeRTOS/LVGL/I2C/NVS), registro no CMake, contrato espelho, uso de `ocv_from_terminal_mv` no seed e na reancoragem, alvos `.PHONY`/`_bin`/objetos incrementais/agregado/clean no Makefile e rastreabilidade no code-map. |

## Dependencias e composicao

### Correcoes BLE de producao

- Os tres caminhos de `PASSKEY_ACTION` copiam a identidade do peer de
  `ble_gap_conn_desc.peer_id_addr`, campo disponível no NimBLE do ESP-IDF
  5.5.5, preservando `addr_type` e token da autenticação.
- `ble_mgr.cpp` drena resultados incrementalmente antes de publicar o terminal
  do scan; a fila bounded da UI reserva/recupera um slot para `scan_finished`,
  inclusive quando chegam 8 ou mais anuncios.
- O tipo de endereco local e inferido no sync e reutilizado em pair/connect/
  reconnect. O teardown usa comando de parada e espera bounded, sem delete
  forcado da task.
- A persistencia usa `bonds_v2`, preserva blobs novos validos no legado e
  descarta apenas blobs antigos de quatro campos sem `addr_type`, com erase
  fail-closed e log acionavel exigindo novo pareamento.
- `cyberdeck_ui.cpp` cruza endereco e `addr_type` em lookup tipado e preenche
  cada membro da union de comando explicitamente, sem aliasing entre membros.

Os testes `tests/host/keymap/test_prompt_behavior.py` e
`tests/host/keymap/local_prompt_contract.py` cobrem as duas rotas de
renderizacao do prompt local: o prompt desaparece enquanto
`cyberdeck_ble::state_machine::owns_input()` e verdadeiro e reaparece apos a
liberacao. `test_ble_state_machine.cpp` cobre as transicoes de busca ativa,
resultado vazio e resultado nao vazio, incluindo a preservacao da navegacao.

### SoC estimado e corte de carga (REQ-BAT-011/012, TEST-SOC-01..36)

O percentual do header deixou de ser leitura direta da tensao terminal: a
politica alimenta `cyberdeck_battery_soc` com o estado classificado
(`charging = state == charging`, `present = state != absent`) e o intervalo
desde a ultima amostra **valida** medido no adaptador com `esp_timer_get_time`
(`s_last_valid_sample_us`, saturado em 60001 ms). O seed e a reancoragem usam
`ocv_from_terminal_mv`; a reancoragem exige 60000 ms continuos com |I| <= 15 mA,
sem carregar e com bateria presente, mais `anchor_confirmations = 3` amostras
consecutivas com o mesmo alvo OCV, ocorre uma unica vez por episodio de repouso e
grava o centro do bin (`target*10000 + 5000`). O teto do acumulador usa a mesma
convencao de centro de bin (`100*10000 + 5000` = 100,5 %), com o display ainda
limitado a 100 por `clamp_percentage`; sem esse meio ponto a primeira unidade de
integracao no bin de 100 truncava para 99 logo apos a ancoragem (defeito medido
no fw 1.5.0). A folga e finita: o display sai de 100 depois de 0,5 % de carga
(5000 unidades; ~3,3 h a 3 mA). O valor publicado nunca varia mais de um ponto
por amostra e a integracao em repouso nao e descartada por reancoragens
repetidas.

O corte de carga usa a tensao **terminal** (`charging && >=8200 mV`) e o latch
libera apenas por SoC <= 90 (primeira amostra, fora de `charging`). O limiar
acompanha a escala de percentual: 90 % da janela de 2100 mV cai em ~7890 mV, a
mesma banda fisica de ~210 mV do release anterior de 85 % na janela
6000..8230 mV (7895 mV). O que importa e a banda fisica, nao o numero exibido.
Tambem liberam 5 amostras
consecutivas com estado confirmado `battery`/`absent` (sem fonte externa) ou
`set_protection_enabled(false)`. A clausula autonoma de release por
`state != charging` foi removida (o estado so aparece como guarda
`current_state_ != charging` do release por SoC), assim como
`protection_enter_percentage`.

Escala de corrente: `current_ma_from_raw` (300 uA/LSB) e a unica conversao usada
pelo reader e, portanto, pelos dois campos de corrente do `battery protection
status` (`current_ma` e `ina_current_ma`). `1525` e o divisor derivado da
calibracao `0x0D55` nao existem mais no host; o registrador de calibracao e a
conversao de tensao de 1,25 mV/LSB permanecem.

Matriz: TEST-SOC-01..18/26 em `test_battery_soc.cpp`, TEST-SOC-19..26 e
TEST-SOC-36 (ordem classificacao -> estimador, com o guarda de release por
estimativa nao semeada na extensao do TEST-SOC-17) em
`test_battery_protection.cpp`, TEST-SOC-29/30 em `test_battery_contract.cpp` e
`test_battery_reader_contract.py`, TEST-SOC-31 em
`test_battery_reader_contract.py`, TEST-SOC-32/34 em
`test_battery_protection_contract.py`, TEST-SOC-33/35 em
`test_battery_soc_contract.py`. TEST-SOC-37/38/39/40 tambem ficam em
`test_battery_soc.cpp`: ancoras de repouso pos-corte (8103/8106/8112/8116 mV) no
plato de 100 % por dez minutos a 1 Hz, estimulo de oscilacao atravessando a
fronteira 94/95, movimento maximo de 1 ponto em dez minutos (com final 100) e o
headroom de meio ponto do teto (37 passos de 16 mA/60 s ainda em 100, o 38o em
99, provando que o plato nao congela). Roteiro fisico em
`tests/manual/battery-soc-validation.pt-BR.md`.

### Status textual da bateria

### Regressoes BLE de runtime

`ble_mgr.cpp` confirma `ble_gap_disc_active()` antes de cancelar uma busca
anterior, registra de forma bounded o callback terminal `DISC_COMPLETE` (token,
arg, reason e estado ativo) e recupera um slot do dispatch antes de desistir de
publicar `scan_finished`. `cyberdeck_ui.cpp` avanca o deadline puro da busca
em todo tick do timer LVGL, antes de depender da fila/observer, mantendo o
timeout como fallback quando o callback terminal da stack nao chega, inclusive
para buscas iniciadas pelo shell.

O processamento da fila BLE marca explicitamente a chegada do terminal para
renderizar a lista de resultados mesmo quando uma busca bem-sucedida nao gera
notice textual; isso evita deixar apenas a mensagem `Bluetooth search started.`
no terminal. `ble_mgr` copia observers sob mutex e invoca callbacks fora da
secao critica, alem de registrar publicacoes sem observer ou com timeout de
mutex em mensagens bounded sem payload de dispositivo.

`components/cyberdeck/include/platform/sensors/cyberdeck_battery_protection.h`
declara `state_name`, `charge_signal_name` e `format_status_line`; a
implementação permanece pura em
`components/cyberdeck/src/platform/sensors/cyberdeck_battery_protection.cpp`.
`format_status_line` recebe um único `snapshot` e produz, sem alocação ou
ESP-IDF, o formato exato
`battery: state=%s charge=%s available=%s voltage_mv=%ld current_ma=%ld percentage=%ld protection=%s charger=%s\n`,
com buffer bounded, terminação NUL quando há capacidade e `capacity == 0`
seguro. `cyberdeck_ui.cpp` usa o formatter no comando `battery protection
status`, sem tabelas locais nem getters live adicionais.

### ESP-IDF e componentes

`components/cyberdeck/CMakeLists.txt` registra todos os fontes de producao e
declara dependencias de LVGL, BSP, I2C master, Wi-Fi, rede, FreeRTOS, SD/FATFS,
libssh e HTTP server. `main/idf_component.yml` declara ESP-IDF 6.1,
`esp_lvgl_port`, LVGL diretamente na faixa `>=9.6.0,<10.0.0`, ESP-Hosted 3,
`esp_wifi_remote` 1.6.5, cJSON do Component Registry, libssh e o override local
de `sock_utils`. IDF 6 moveu o componente `json` para fora do SDK; o componente
usa `espressif/cjson`. A compatibilidade `components/cyberdeck/libssh_idf6_compat/termios.h`
e o include/define privado do alvo libssh adaptam a mudança de caminho do
header termios do IDF 6, sem alterar `managed_components`. O BSP declara
`esp_driver_i2s` diretamente para satisfazer a verificação de dependências de
headers do IDF 6. `sdkconfig.defaults` habilita `CONFIG_FATFS_FS_LOCK=5`
(protege os cinco VFS FAT slots contra rename/unlink de arquivos abertos) e
`CONFIG_FATFS_TIMEOUT_MS=1000`; a task `wifi_audit_io` ainda impõe deadline
próprio de 2 s para chamadas SD/VFS.

### Overlay local

`components/sock_utils/` substitui a dependencia gerenciada de mesmo nome:

- `src/getnameinfo.c`: AF_INET, AF_INET6 e IPv4-mapped.
- `include/netdb_macros.h`: flags `NI_NUMERICHOST`, `NI_NUMERICSERV` e `NI_DGRAM`.
- `test/host/main/test_getnameinfo.cpp`: validacao host dual-stack.

`components/usb_host_uac/` substitui `espressif/usb_host_uac` 1.5.0:

- `uac_host.c`: copia local com correcao no rotulo `fail:` de
  `uac_host_device_open`. O upstream apagava a interface antes de liberar o ring
  buffer, o que dereferencia `NULL` quando a abertura falha antes da interface
  existir (dispositivo sai do barramento) e usa memoria liberada no caminho
  restante; o resultado era panic e reboot do Tab5. A correcao libera o ring
  buffer antes e apenas com a interface viva.
- `main/idf_component.yml` resolve a dependencia via `override_path`; o
  `test_usb_audio_host_contract.py` falha se o rotulo voltar ao formato upstream.

### Concorrencia

- UI/LVGL: atualizacoes protegidas por `bsp_display_lock`.
- Teclado fisico: fila FIFO bounded de 8, despacho por `lv_async_call` e wake explícito da task LVGL após o enqueue.
- SSH: task dedicada e callbacks coordenados com a UI.
- Bateria: task `ina226` faz I2C a cada 1 s e publica sob mutex; a UI apenas copia o snapshot e altera LVGL no contexto do display.
- Protecao de tela: a restauracao ocorre no boot antes do timer; a UI apenas enfileira snapshots e a task `screen_nvs` executa a escrita NVS fora da task LVGL.
- Wi-Fi: callbacks de eventos publicam snapshots; workers/coordinators executam I/O. A auditoria usa `wifi_audit` para snapshot/hand-off e `wifi_audit_io` para a transação FatFs com timeout bounded e ownership do adapter/sink.
- Screenshot: mutex de requisicao e lock de display apenas durante captura.
- Ponte serial: task `serial_brg` fora da stack do LVGL; frames e logs
  compartilham mutex de escrita no driver USB Serial-JTAG; `ui.*` usa
  `bsp_display_lock` + `lv_async_call`, e a injecao de teclado respeita a fila
  bounded de 8 com delay entre eventos.
- Log: ring buffer e processamento incremental para evitar overflow de stack.

## Matriz producao -> testes host

| Producao | Testes principais |
| --- | --- |
| `tab5_keyboard_keys.cpp` | `test_keymap.cpp` (alias nomeados, inclusive `"tab"` -> tab char, com prova negativa de que `"space"` mantem o mapeamento anterior) |
| `tab5_keyboard.cpp` (`emit_event`) | `test_keyboard_input_contract.py` (alias restrito ao token exato `"tab"` -> 1 byte Tab; `"space"`/demais tokens crus preservados) |
| `tab5_keyboard_event.cpp` | `test_keyboard_event.cpp` |
| `components/cyberdeck/include/apps/shell/cyberdeck_shell_help.h` + `cyberdeck_shell_utils.cpp` | `test_shell_utils.cpp` (inclui parsers audit/survey, duração, export/confirm masked e unmasked, `screen on|off|timeout <0-1440>`; catálogo legado mantém 12 blocos (38 linhas = 12 tags + 26 indentadas) com header de tag, usage-indentado e linhas de parâmetros, igualdade com fixture tagged e determinismo) |
| `tests/host/keymap/test_{wifi,ssh,bluetooth,battery,screen,event_log}_console.cpp` + `test_console_dispatch.cpp` + `tests/host/keymap/Makefile` | `test_console_apps`, `test_console_dispatch` (`test_event_log_console`, `test_screen_console`, `test_battery_console`, `test_bluetooth_console`, `test_ssh_console`, `test_wifi_console`) | `test_console_dispatch.cpp` cobre o seam completo: runtime real + manifestos reais + `execute_line` + porta, inclusive com o app parado (comando continua respondendo). Oráculos comportamentais das seis aplicações de comando: cada alvo liga a camada pura real contra uma porta falsa e fixa as mensagens exatas herdadas do switch (status, erros, `usage:`, blocos de `battery protection status`), o efeito na porta (uma chamada por verbo, nunca em forma desconhecida), o reset de estado por sessão (`log lines`, `wifi survey duration`) e a forma do manifesto (id, comando, `owns_console`, dependências, usage de help). `test_ble_command_parse.cpp` passou a exercitar o console Bluetooth em vez do parser antigo. Cobertura do gate: as seis TUs de console são ligadas de verdade (monolítico por app + objetos por TU em `test_console_dispatch`), então são elegíveis ao gcovr e não podem entrar na allowlist; as cinco de `battery/event_log/screen/ssh/wifi` só são ligadas por esse bloco, por isso o agregado `test` o executa ANTES de image/music/contratos — um alvo posterior que falhe não remove mais a cobertura delas do JSON (o `bluetooth` também aparece via `test_ble_command_parse`). |
| `components/cyberdeck/include/apps/shell/cyberdeck_shell_help.h` + `cyberdeck_shell_utils.cpp` + `cyberdeck_local_shell.cpp` + `cyberdeck_shell_session.cpp` | `test_help_unification.cpp` (paridade do catálogo compartilhado, texto exato `[terminal]`/`[app]`, estimativa de tamanho renderizado e verificação estrutural independente de hierarquia header/usage/parâmetro sob `TEST-HELP-HIERARCHY-02`) e `test_shell_session.cpp` (help dinâmico, manifests registrados, precedência/collision, sem lifecycle start, tags e determinismo); `help_unification_contract.py` verifica fonte canônica, fórmula/reserve de tamanho e ausência de listas literais independentes nas rotas de shell/UI |
| `cyberdeck_screen_protection.cpp` + contrato puro `contracts/cyberdeck_screen_protection.h` | `test_screen_protection.cpp` (default 2 min, limites 0/1/2/120/1440, parsing decimal estrito, zero desabilitando com preservacao do ultimo positivo, reject 1441 sem mutacao, restore/snapshot NVS, transicoes exatas do timer e independencia de power on/off) |
| `screen_off.cpp` + `cyberdeck_ui.cpp` + `cyberdeck_shell_utils.cpp` + `cyberdeck_serial_bridge.cpp` + `app_main.cpp` + `cyberdeck_shell_help.h` | `test_screen_protection_contract.py` (rotas de comando, literal `screen [on|off|timeout <0-1440>]` na linha do bloco screen do catalogo compartilhado (4 campos, incluindo parametros) com delegacao `cyberdeck_help_text()` -> `cyberdeck_shell_help::text()`, fixture `contracts/cyberdeck_help.h` e os dois testes comportamentais que a comparam, timer LVGL, persistencia/restauracao NVS, default seguro, init NVS antes do adapter, duplo toque e caminho transitivo `ui.type` -> `inject_text_segmented`/`inject_enter` -> `cyberdeck_keyboard_input`; o alvo do Makefile declara todos esses arquivos como pre-requisitos) |
| `cyberdeck_history.cpp` | `test_history.cpp` |
| `cyberdeck_edit_line.cpp` | `test_edit_line.cpp`, `test_prompt_behavior.py` |
| `cyberdeck_local_shell.cpp`, `cyberdeck_cat_worker.cpp` | `test_local_shell.cpp` (raiz virtual `/`, caminhos relativos/absolutos, rejeição do alias `/sdcard`, confinamento, operações e regressões de segurança; inclui secure-open/opendir para arquivo, diretório, symlink, traversal e tamanho; inclui `test_top_level_image_targets` para `/imagens` (POS-REL2-22/23, NEG-REL2-34/48..51); focado atual: 1138 checks), `test_cat_multiline.cpp` (API dedicada com cwd `/` e alias físico rejeitado, LF/CRLF/tabs/UTF-8, marcador final, bytes inválidos, limite exato de 12288, NUL embutido e sufixo após newline preservados para sanitização), `cat_contract.py`, `test_cat_multiline_contract.py` (contrato estrutural de ponteiro+tamanho explícito, textarea multiline/max-length, limite UTF-8 e payload completo até append), `test_cat_lifecycle_sanitization_contract.py` (ramos sem task vs. com task, drain/join/ack, reset sincronizado, callback/generation e sanitizacao), `test_cat_start_teardown_start_contract.py` (restart e invalidacao stale), `test_cat_stack_footprint_contract.py` (regressao do stack minimo do worker), `test_cat_worker_path_safety_contract.py` (proibe o caminho worker->shell/resolve/path/vector e exige API cat-specific heap/bounded), `local_shell_security_contract.py`, `local_shell_tokenizer_contract.py` (tokenização e contrato estrutural do root `/`), `test_prompt_behavior.py`, `test_local_prompt_contract.py` |
| `cyberdeck_shell_completion.h` + `cyberdeck_shell_completion_scan.cpp` (REQ-TAB-01/02/03/05) | `test_shell_completion.cpp` (token sob o cursor, posicao de verbo x caminho, `cd` somente diretorios, cwd virtual com `.`/`..` e `/sdcard` recusado, prefixo comum, zero candidatos, lista truncada, formatacao bounded, `set_line`, consistencia `kPathCommands` x `cyberdeck_shell_help::kCatalog`, varredura real em fixture com ocultos/nome com espaco/symlink/namespaces/limite de candidatos; 242 checks, incluindo a porta de display `cyberdeck_ui_post` contra o shim completo) |
| `cyberdeck_shell_session.cpp` + `cyberdeck_completion_worker.cpp` + `cyberdeck_ui.cpp` (REQ-TAB-03/04/05) | `test_shell_session.cpp` (sequencia de Tab, segundo Tab lista, zero candidatos, porta assincrona com `directory_only`, token stale/replay/linha editada, porta recusando, Tab literal em SSH/senha/Wi-Fi (fisico e virtual), resultado truncado, cache/reenumeracao, cursor no meio do token, ausencia com BLE dono da entrada; 249 checks), `test_shell_completion.cpp` (metade host do worker: recusa fail-closed de `start`/`enqueue`, `quiesce` e `teardown` idempotentes) e `test_shell_completion_worker_contract.py` (contrato estrutural do corpo ESP_PLATFORM e da porta: lease READ antes da varredura, recusa sem lease, fila nao bloqueante com token/bounds, entrega gated por lifecycle agendada por `cyberdeck_ui_post::post`, join bounded antes de liberar a fila, ordem agendamento->wake e recusa sem wake na porta, worker sem `lv_*`/`esp_lvgl_port`, wiring de start/teardown/bind da UI, com 22 mutacoes rejeitadas; A0 (NEG-CLICK-DEINIT-A0-01..15): `cyberdeck_ui_init` NAO chama mais `destroy_ui_resource_handles`/stop/join/free em nenhum dos exits de falha (inclusive `s_keyboard_dispatch.start`): cada um retorna via `ui_init_failed(err)`, que apenas marca `s_ui_init_failed` (sticky) + `s_ui_ready=false` e preserva a UI parcial/alvos sob o display lock ja detido por `app_main`; `ui_ingress_open()` (ready && !falha) fecha teclado/OTA/12 timers E os 5 handlers de touch/edicao (`focused`/`virtual_keyboard_changed`/`terminal_insert`/`terminal_changed`/`terminal_key`/`music_indicator_action`) antes de qualquer acesso/`execute_line` em UI parcial, mantendo o modal/touch fisico normais no boot ok E os callbacks tardios de worker (`on_completion_result`/`on_cat_result` retornam antes de qualquer deref de UI, sem mudar a posse do resultado/buffer) de forma sticky sem esperar worker; `ui_init_failed` tambem chama `cyberdeck_display_click::DRAIN (A1, nao destrutivo): `gate.pending_jobs_` conta jobs (`job_reserved` +1 na reserva ANTES do enfileiramento; `job_freed` -1 exato no free final, zumbi invalidado continua contado) e o injector expoe `drain_pending(budget_ms)` que publica `fence_nowait()` e espera bounded FORA do display lock ate `pending_jobs==0 && in_flight==0 && active_tickets==0` -> `ack`; senao `timeout` retendo jobs/targets para retry com budget novo, sem cancelar/invalidar/liberar/tocar alvo; sem caller em UI/app_main ainda. close_admission_nowait()` -> `gate::fence_nowait()` (store atomico release do `sticky_fence_`, SEM std::mutex e sem aguardar callback) e marca `s_ui_click_ingress_closed`, fechando clique/touch SINTETICO sem afetar touch fisico real; `schedule`/`enter` rechecam o fence atomico ANTES e DENTRO do lock, `resume` nunca rearma depois dele (restart serial nao reabre) e `arm` usa `try_to_lock` (fail-closed com o fence ja publicado quando o mutex esta tomado). IMU: `imu_reader_stop` foi dividido em `imu_reader_stop_lvgl` (SO o timer LVGL, chamado por `app_main` com o display lock detido) + `imu_reader_stop_sensor` (stop/unregister/delete, chamado DEPOIS do unico unlock via `stop_sensor_after_ui_failure`, sem LVGL), mantendo `imu_reader_stop()` como compat fase 1+2 para callers normais; a falha de alocacao do timer em `imu_reader_start` roda SO `imu_reader_stop_lvgl()` e o `app_main` desbloqueia UMA vez e chama `imu_reader_stop_sensor()` fora do lock (reset desse caminho preservado; ampliar sem-reset exige decisao humana). **Estado A0 atual (host, sem device)**: os 5 handlers de touch/edicao (`focused`/`virtual_keyboard_changed`/`terminal_insert`/`terminal_changed`/`terminal_key`) checam `ui_ingress_open` antes de UI; `on_keyboard_event` tambem; SSH/Wi-Fi/BLE so enfileiram e os timers de drenagem sao guardados; `on_completion_result`/`on_cat_result` guardados; `process_ota_confirmation`/`ota_decision_button` guardados. O start-failure do IMU usa so `imu_reader_stop_lvgl` sob lock e `imu_reader_stop_sensor` fora; o reset desse caminho (falha de IMU) e deliberadamente preservado e fica FORA da excecao A0. Clique sintetico in-flight NAO e alcancavel em A0: o unico produtor (`ui.click`/`ui.tap` -> `click_at` -> `schedule_click`) pertence a ponte serial, que so inicia em `cyberdeck_system_apps_start()`; `app_main` retorna no erro de `cyberdeck_ui_init` antes dessa chamada, entao nenhum clique pode estar agendado/em voo quando o fence e publicado; um recheck pos-fence em `send_clicked_async` seria defesa em profundidade para uma futura ponte iniciada antes, classificada **A1**, nao requisito A0; o contrato host pina essa ordem. Sinks `LV_EVENT_CLICKED` fora dos 5 (`header_view::music_clicked`, `music_view` selected/clicked, `screen_off`) nao recebem clique sintetico em A0 (mesma ordem); `screen_off` nem existe no init falho. **Header music RESOLVIDO (coder, 16:3x)**: `music_indicator_action` agora checa `ui_ingress_open()` ANTES de `portal_input_allowed` e de `execute_line("music")`; o contrato host pina essa ordem e PASS (toque fisico normal no boot ok segue funcionando). **`terminal_geometry_changed` = harmless geometry, com evidencia**: e callback `LV_EVENT_SIZE_CHANGED` da surface do terminal e so chama `render_terminal()`, cuja primeira linha e `if (!s_terminal) return;`; `s_terminal` e atribuido em `cyberdeck_ui_init` somente DEPOIS do ultimo `return ui_init_failed(...)` (timers ~3525, `s_terminal_view.create`/`s_editor_view.create` ~3533-3535; assignment ~3537) e nao ha exit de falha depois disso. Assim, em toda falha em que o callback de geometria esteja registrado, `s_terminal` e null e o callback nao toca UI parcial; nao precisa guarda antes do primeiro acesso. O contrato pina render null-first + assignment pos-ultimo-exit + registro em `LV_EVENT_SIZE_CHANGED`. O toque da surface do editor parcial (`pressed`/`released` -> `editor_view_action("scroll")` -> `render_terminal` null-guarded; `resized` -> `layout()` guardado por `surface_`/`status_`) e `begin_touch`/`scroll_from_touch` do terminal (so estado interno valido da view) tambem sao harmless. `music_view` fica `set_visible(false)` ao fim do create e falha parcial chama `destroy()`; `screen_off` nem existe no init falho. A0-14/A0-15 (modal/Enter/Esc/touch fisico real e boot) permanecem **structural-only**; fault-injection LVGL/Tab5 e device pendentes. `destroy_ui_resource_handles` agora e `bool` fail-closed: listener Wi-Fi bounded remove primeiro, `return false` antes de keyboard/completion teardown quando o ACK falha) e `test_shell_help`/`kLegacyHelpPinned` para a paridade do inventario de comandos |
| `cyberdeck_shell_session.cpp` (`expand_app_file_operand` com dois ramos: VFS `/data|/system` e root-SD lexical, REQ-REL-01..12) + help do manifesto `cyberdeck.image_viewer` | `test_shell_session.cpp` (camadas S: sonda `file_operand_probe` registrada no runtime real prova o operando entregue ao app e a linha preservada em echo, histórico e event log; v1 POS-REL-01..11 e NEG-REL-01..17 (incl. 05/09b/10b/16), 18, 19, 20..24 (incl. 20b), 26..32, 33, 34..41; ramo root-SD POS-REL2-01..04, 07..13, 15..18 e NEG-REL2-01..07, 09..22, 27, 28, 33, 36, 37, 39..41 — cwd `/`, `/imagens`, `/fotos`, `/data2`, `/dev2`, `dev` como subdiretório físico, metadata/`sdcard` recusados como cwd e como primeiro componente, traversal/`.`/`..`/componente vazio/`\`/aspas literais, tetos próprios do ramo (65 B e 17 componentes) contra os 64 B/16 da v1, 128/129 B, UTF-8 e case, orçamento exato de 256/257 bytes, symlink lexical e cwd removido; 375 checks), `test_local_shell.cpp` (`test_top_level_image_targets`: `/imagens/a.bmp` e `/imagens` abrem/listam pelo backend confinado, `..`, `//`, 257 B e diretório de topo trocado por symlink falham; POS-REL2-22/23, NEG-REL2-34/48..51), `test_shell_session_contract.py` (estrutural: TU da sessão sem `stat`/`lstat`/`readlink`/`opendir`/`std::filesystem`, ramo VFS ainda exige namespace + backend de filesystem, metadata em pass-through e orçamento em `install_operand`; também detecta a forma de chamada não qualificada (`stat(`/`open(`); 10 mutações rejeitadas), `test_shell_help.cpp` (golden `TEST-IMG-HELP-02` com o texto novo do parâmetro `image <path>`) e `test_shell_help_contract.py` (`IMAGE_USAGE` reconciliado com o manifesto real) |
| `event_log_recent.cpp` + Kconfig/log shell | `test_event_log_recent.cpp` (default 20 preservado, capacidade 64, faixa 1..64, wrap/clamp/ordem e canário), `test_event_log_contract.py`, `test_event_log_config_contract.py` (contrato estrutural do anel e binding Kconfig), `test_shell_session.cpp` (parser/sessão e `log lines 40` com 40 eventos) |
| `cyberdeck_clock.cpp` | `test_clock_formatter.cpp` |
| `cyberdeck_wifi_indicator.cpp` | `test_wifi_indicator_state.cpp` |
| `cyberdeck_wifi_icon.cpp` | `test_wifi_icon_layout.cpp` |
| `cyberdeck_ui.cpp` (roteamento Enter Wi-Fi) | `wifi_enter_dispatch_contract.py` |
| `cyberdeck_wifi_menu.cpp` | `test_wifi_menu.cpp` |
| `cyberdeck_wifi_state_machine.cpp` | `test_wifi_state_machine.cpp` |
| `cyberdeck_wifi_event_dispatch.cpp` | `test_wifi_event_dispatch.cpp` (resultado tipado de admissao, incluindo fila cheia sem ACK), `test_wifi_dispatch_contract.py`; isto nao limita a espera do callback ESP nem libera o portal |
| `cyberdeck_wifi_persistence_queue.cpp` | `test_wifi_persistence_queue.cpp` |
| `cyberdeck_wifi_persistence_coordinator.cpp` | `test_wifi_persistence_coordination.cpp` (admissao tipada, producer/persist ACK sob barreira, predrain sticky, retry fail-closed e deadline tick wrap); `wifi_mgr.cpp` consome `admit_got_ip` e diagnostica fila cheia sem expor credenciais |
| `cyberdeck_terminal_filter.cpp` | `test_terminal_filter.cpp` (inclui `test_remote_prompt_is_preserved_literally`: prompt tipico/variantes/ANSI/UTF-8/`ssh> ` preservados byte a byte, CR e CRLF normalizados em um LF, filtro sem acrescentar quebra; e `test_remote_prompt_survives_partition_invariance`: mesmo texto em qualquer fatiamento, com CR isolado resolvido no flush idempotente) |
| `cyberdeck_ssh_line_composer.cpp` | `test_ssh_line_composer.cpp` |
| `cyberdeck_net_coordinator.cpp` | `test_net_coordinator.cpp` |
| `cyberdeck_wifi_audit.cpp` (worker passivo/local, snapshot versionado, SSID do driver limitado ao array, scratch/resultado grandes fora da stack e persistência save confinada; lifecycle/token, guard single-shot e descarte stale/cancelado; backend `wifi_audit_io` bounded fora da UI delega ao seam transacional) | `test_wifi_audit.cpp`, `test_wifi_audit_contract.py`, `test_wifi_audit_save.cpp`, `test_wifi_audit_save_contract.py` (conteúdo/sanitização/formato, destino e colisão, persistência/ACK e contrato structural do seam; inclui policy audit/survey, limites payload, recovery/rollback e ownership/quarentena do backend; sem evidência de FatFS runtime) |
| `cyberdeck_wifi_audit_persistence.cpp` (seam de filesystem injetável em produção; adapter nativo e coordinator de completion) | `test_wifi_audit_persistence.cpp` (sucesso com payload real e ACK após publicação; write/fsync/close/rename; destino timestampado em `/sdcard/wifi-audit/`; sidecars `.tmp`/`.bak` derivados de `make_transaction_paths`; destino existente; recovery; rollback e preservação; single-shot/fila cheia; ACK retido; concorrência enqueue/publish e teardown concorrente com pump_one/enqueue/drain), `test_wifi_audit_persistence_contract.py` + `contracts/cyberdeck_wifi_audit_persistence.h` (Makefile/CMake/code-map; ambos os fontes de teste têm exceção explícita no `.gitignore`; a validação de `BINS` ancora a correspondência em definições reais `BINS :=`/`BINS +=`, ignorando menções em comentários, com controles de regressão positivo/negativo) |
| `cyberdeck_ui.cpp` + `cyberdeck_shell_utils.cpp` + `cyberdeck_wifi_audit.cpp` + `cyberdeck_wifi_audit_persistence.cpp` (contrato TDD do fluxo `wifi audit`/`wifi audit save`) | `test_wifi_audit_save.cpp` (comportamental host: renderização silenciosa em `collecting`, linha terminal exata em `ready`/`error`, `<missing>` somente no snapshot final, diretório, timestamp, colisão, sidecars, falhas, rollback e ACK; exercita a implementação de produção) e `test_wifi_audit_save_contract.py` (contrato estrutural de parser/UI, gate de `process_wifi_audit`, renderização once-only, GMT-3 e compatibilidade serial transitiva `exec_ui_type` -> `inject_text_segmented`/`inject_enter` -> `cyberdeck_keyboard_input`, sem hardware) |
| `screenshot_bmp.cpp` | `test_screenshot_bmp.cpp` |
| `cyberdeck_window_manager.cpp` + `cyberdeck_window_manager_adapter.cpp` + `cyberdeck_terminal_view.cpp` + `cyberdeck_ui.cpp` + `components/cyberdeck/CMakeLists.txt` + `tests/host/keymap/Makefile` (REQ/AC-8.1..8.7 / TEST-WM-01..07 + TEST-REG-8-BAR, Fase 8) | `test_window_manager.cpp` (comportamental host: superficies, foco, teardown, notificacoes, adaptador contra o shim LVGL completo e `bar_layout_scenario` para a regressão BUG-8-WM-BAR) e `test_window_manager_contract.py` (contrato estrutural: pureza dos headers, `view_context` opaca, LVGL somente no adaptador, `system_bar`/`content` pela raiz composta, linha fixa da barra e coluna flex sem altura explícita no content, teclado virtual em overlay, ordem teardown antes de `deinit`, guardas de limite/handles obsoletos e wiring CMake/Makefile/guard de cobertura) |
| `cyberdeck_ui.cpp` + `cyberdeck_wifi_survey_export_controller.cpp` + `cyberdeck_wifi_survey_export_lifecycle.cpp` | `test_boot_sequence.py`, `test_keyboard_input_contract.py`, `test_ui_resource_contract.py`, `test_wifi_survey_integration_contract.py`, `test_wifi_survey_quiesce_contract.py`, `test_wifi_survey_export_controller.cpp`, `test_wifi_survey_export_lifecycle.cpp` (TEST-SURVEY-LIFECYCLE/EXPORT, TEST-PORTAL-OWNER-SURVEY-01..04) | `test_ui_resource_contract` verifica estruturalmente init/deinit, ownership, fases fail-closed, timers e preservação dos recursos app-lifetime de export (inclusive `s_wifi_survey_export_done` dobrado na fase existente); o contrato de quiesce valida os caminhos reais da UI: `admit`/`commit` delegando ao lifecycle, enqueue/start_gate/cancel como side effects, sentinela de receive + release da gate, `persisted` antes do resultado e sucesso durável nunca convertido em `failed` com fila cheia, `done` antes do `vTaskDelete(nullptr)`, init sem segundo worker/fence sticky e quiesce sem LVGL. `test_wifi_survey_export_lifecycle` exercita o seam com barreiras (domínio fence/admissão, gated cancelado, ACK de I/O, orçamento zero, timeout sticky, duplo quiesce, clock regressivo). O contrato de survey verifica wait sequence-matched bounded, drain e delete depois de callback completion ou quarentena em timeout; nenhum deles simula runtime FreeRTOS, callback tardio real ou corrida de execução. |
| `main/app_main.cpp`, `cyberdeck_ui.cpp` | `test_boot_sequence.py` (ordem SD/UI, montagem física `/sdcard` e root virtual `/`) |
| `imu_reader.cpp` | `imu_sensor_contract.py` (callback Sensor Hub, `sensor_handle_t` obrigatorio para `bsp_sensor_init`, proibicao especifica da leitura direta `imu_acquire_acce(`, timeout/fallback seguro, semaforo estatico nao destruido enquanto callback pode executar, rollback de registro/start/timer, ownership e teardown repetido de handler/sensor/timer, e continuidade da rotacao) |
| `battery_status.cpp` + `ina226_reader.cpp` + `battery_protection.cpp` + contrato puro `contracts/cyberdeck_battery.h` | `test_battery_contract.cpp` (REQ-BAT-001/002: tensao `bus_voltage_mv`, janela `6000..8100`, saturacao, estados charging/discharging/neutral, zero/indeterminado e ausencia explicita), `test_battery_reader_contract.py` (REQ-BAT-001/002/004/005/006: `0x41`, `0x4527`/`0x0D55`, conversao do registro de tensao, task 1 s, mutex/snapshot, exclusoes, sensor-only, composicao pelo adaptador e nao-fatal; a UI consome a entrada de bateria apenas pelo seam de snapshot do adaptador, `battery_protection_get_policy_snapshot` ou `battery_protection_get_snapshot`, sempre declarado no header do adaptador, e nao pode conter nenhuma referencia direta ao reader INA226, seja chamada ou include), `test_battery_protection.cpp` + `test_battery_protection_contract.py` (politica e adaptador reais, sem hardware) |
| `cyberdeck_battery_view.cpp` + contrato puro `contracts/cyberdeck_battery_view.h` | `test_battery_view.cpp` (REQ-BAT-UI-001..005 / AC-BAT-UI-001..006: `resolve` sobre a matriz total de estado/sinal/disponibilidade/corrente/percentual; absent sempre glyph externo sem percentual; política `state`/`charge` preservada para proteção/CHG_EN; somente `current_ma < -current_uncertainty_ma` seleciona glyph de carga; sem carga real usa glyph de bateria para bateria/external; `unknown`/INA indisponível oculta; clamp 0..100; `from_snapshot` propaga corrente sem inventar entrada; glyph não depende do nível; regressão CHG_STAT preso em low) e `test_battery_view_contract.py` (view pura sem ESP-IDF/FreeRTOS/LVGL/I2C/NVS/BSP, LVGL delega `from_snapshot`/`resolve`, tabela de glyph, percentual vazio quando `show_percentage` falso e grupo oculto quando `visible` falso). O alvo liga a view com a política pura de `cyberdeck_battery_protection.cpp`, sem ESP-IDF, LVGL, I2C, NVS, simulador, Serial Automation Bridge ou hardware. |
| `cyberdeck_battery_json.cpp` + `screenshot_server.cpp` | `test_battery_json.cpp` (TEST-BAT-JSON-01..08: documento e ordem exatos, `null` para valor desconhecido, snapshot indisponível, snapshot válido sem leitura INA, limites de buffer e de `kMaxJsonBytes` com falha fechada, `schema`=1 e tokens canônicos de `state_name`/`charge_signal_name`, negativos/int64, escape do `fw_version` e `sampled_age_ms` derivado) e `test_battery_http_contract.py` (REQ-BAT-HTTP-01..05: rota `GET /battery` na tabela com `max_uri_handlers = 3` e rollback por `httpd_stop`, 405/403/503, ausência de I2C/reader/`battery_protection_get_snapshot(`/display lock/escrita no caminho do handler, `application/json` + `Cache-Control: no-store` + envio único + 500 somente na falha do formatter, `/screenshot` e `/events.txt` intactos, getter de timestamp sob o mutex de snapshot, dominio monotônico de `sampled_age_ms` (adapter e handler usam `esp_timer_get_time()`), registro no CMake/Makefile/code-map e piso de versao 1.4.0 (formato MAJOR.MINOR.PATCH sem zero-padding, comparado como tupla numerica: releases posteriores continuam verdes); nenhum dos dois abre hardware). |
| `cyberdeck_ui.cpp` + `cyberdeck_wifi_icon.cpp` + `cyberdeck_battery_view.cpp` + `battery_protection.cpp` + `app_main.cpp` | `test_battery_ui_contract.py` (REQ-BAT-002/003/004/006/010 + REQ-BAT-UI-004/005: grade direta 30/40/30, ordem Wi-Fi/bateria, layout compacto, percentual numerico, um label de icone, um label de percentual e um overlay de negrito ignorado pelo layout, ausencia de selecao de icone por nivel e de ramo `charge_class::` no refresh, ocultacao em falha, timer/snapshot do adaptador sem dependencia direta do reader, amostrador unico de bateria (priming unico em `cyberdeck_ui_init` + `process_battery_protection` no timer de 1000 ms; `update_clock` nao amostra mais a politica, regressao F1), continuacao do boot e rastreabilidade). A selecao de icone foi transferida para a view pura de REQ-BAT-UI: o `refresh_battery_status` consome `battery_protection_get_policy_snapshot` e delega a `cyberdeck_battery_view::resolve`, enquanto `battery_indicator_symbol` fixa o glyph semantico. |
| `cyberdeck_expander_device.cpp` + `cyberdeck_expander_broker.h` + `components/m5stack_tab5/src/bsp_feature_en.cpp` + `tests/host/keymap/Makefile` | `test_expander_broker.cpp` (comportamental host do lease exclusivo `std::timed_mutex`: segundo owner falha dentro do budget, aquisição que falha não libera ownership, reaquisição na MESMA thread falha de forma bounded sem deadlock (regressão da reentrância `init_expander`/`write_chg_enable`), e o lease só volta ao pool na destruição; alvo `.PHONY` `test_expander_broker` com objeto `test_expander_broker/test.o` em `BINS` e `clean`) e `test_battery_protection_contract.py` (estrutural: o caminho de firmware usa `bsp_io_expander1_init` e nunca `esp_io_expander_new_i2c_pi4ioe5v6408`, portanto nenhum handle duplicado/reset físico em runtime; `bsp_feature_en.cpp` mantém WIFI/USB sob o mesmo lease antes da primeira escrita; o lease de setup termina antes de `write_chg_enable` (nenhum lease aninhado; exatamente um lease e uma chamada de CHG_EN) e o cache de nível confirmado começa em `false`, só mudando após escrita bem-sucedida; diagnóstico lê 0x03/0x05/0x07, sem 0x0F raw e sem 0x13, e não escreve; poweroff adquire o lease antes do primeiro write de P4 e preserva o budget de 600 ms; `test_shell_session.cpp` pina a polaridade dos rótulos de latch com tabela derivada de 0x05 (0x80/0x20/0x00/0xA0/0xFF) coerente com `expander_raw: 05=..`) |
| `cyberdeck_serial_bridge.cpp` (REQ-002/003/005/006/007/008/009) — ponte NDJSON bounded, rid/envelopes, UI/sys/wifi, screen.dump chunks/CRC/end, feeder tolerante a logs/fragmentacao; `cyberdeck_cli.py` | `test_serial_ndjson_dispatch.cpp` (bounded/erros/rid/envelopes/UI, inclusive `ui.type` para `screen on|off|timeout`), `test_serial_screen_dump.cpp` (byte-identical chunks/CRC/end), `test_serial_ui_dump_contract.py` (truncamento de texto UTF-8 por nó e limites gerais), `test_serial_cli_tolerance.cpp` (logs/leitura fragmentada), `test_serial_sysinfo_wifi.cpp` (sys.info/wifi contratos), `test_serial_screen_guard.cpp` (lista fechada de comandos recusados com a tela apagada, envelope `screen_off`/{off}/{woke}, tipos em `k_known`) e `test_serial_screen_guard_contract.py` (ordem do guard antes de hit-test/injecao/captura, `screen.status`/`screen.wake` via adaptador `screen_off_*` sob `bsp_display_lock`/`k_display_lock_timeout_ms`, resposta apos o unlock, `internal`/"display busy" na falha do lock e ausencia de `screen_off_turn_on()` fora do bloco, ausencia de side channel para `screen on|off|timeout`) — todos host-only, sem pyserial/hardware; GREEN com a producao criada |
| `cyberdeck_serial_bridge.cpp` `fs.write` (REQ-001..REQ-011) — protocolo rid/type/path/data_b64/size, limite 2048, path safety, strict canonical base64, commit por temp unico/O_EXCL+rename (substituicao atomica no host/no-clobber no ESP/FATFS; nunca remove candidato preexistente), CRC response, NDJSON errors; `cyberdeck_cli.py` `fs.write` (`build_request`, encoding, input/stdin, 2048, strict canonical) | `test_fs_write_dispatch.cpp` (dispatch/validacao/path/size/base64/CRC/preservacao; colisao de temp preexistente/no-clobber), `test_fs_write_cli.py` (parser/build_request/encoding/stdin/limite), `test_fs_write_contract.py` (estrutural: disco/path/atomic/CRC/CLI/Makefile/code-map) — todos host-only, RED antes da producao |
| `cyberdeck_ble_types.cpp` + contrato puro `contracts/cyberdeck_ble_types.h` | `test_ble_types.cpp` (classificacao por `appearance` provavel vs. `unknown`, normalizacao estrita de endereco, sanitizador bounded/UTF-8-safe sem C0/C1, clamp de RSSI, passkey estrito + mascara constante, dedup por endereco com RSSI mais forte e primeiro nome, capacidade 32, selecao com clamp, render deterministico, nomes duplicados, beacon nao conectavel) |
| `cyberdeck_ble_state_machine.cpp` + contrato puro `contracts/cyberdeck_ble_state_machine.h` | `test_ble_state_machine.cpp` (scan assincrono com um unico `start_scan`, deadlines exatos, ownership derivado do estado visivel e liberado silenciosamente apos lista vazia/falha/timeout, quatro classes de mensagem distintas, rejeicao de token obsoleto/zero/duplicado, dispositivo desaparecido nao pareia, passkey exibido so em `status_line` e zerado apos submissao, passkey errado nao encaminha, desfechos bonded/rejected/cancelled/timed_out/failed, conectar/escape/desconectar, orcamento de reconexao com rearme manual, concorrencia scan x reconexao) |
| `cyberdeck_ble_event_dispatch.cpp` + contrato puro `contracts/cyberdeck_ble_event_dispatch.h` | `test_ble_event_dispatch.cpp` (tokens monotonicos compartilhados, publicacao obsoleta descartada sem enfileirar, fila bounded 8 com overflow fail-closed, ordem e propriedade no `drain`, `drop_stale`, geracao manual x automatica, `event_summary` sem digitos do passkey) |
| `cyberdeck_ble_store.cpp` + contrato puro `contracts/cyberdeck_ble_store.h` | `test_ble_store.cpp` (encode determinista com ordem de campos fixa, decode estrito rejeitando campo duplicado/reordenacao/lixo, campo desconhecido rejeitado impedindo contrabandear `ltk`/`irk`/`passkey`, capacidade 16, serialize bounded, deserialize atomico fail-closed, round trip de reboot) |
| `cyberdeck_shell_utils.h/.cpp` + `cyberdeck_shell_help.h` (parser BLE e catálogo help legado, incluindo linha de survey) | `test_ble_command_parse.cpp` (comportamental, agora contra o console Bluetooth: subcomandos aprovados, grafias próximas desconhecidas e nenhum efeito de porta) + `test_help_unification.cpp`/`help_unification_contract.py` (fonte única e igualdade byte a byte com `contracts/cyberdeck_help.h`; sessão acrescenta comandos `[app]`) |
| `ble_mgr.cpp` + `cyberdeck_ui.cpp` + `app_main.cpp` + `components/cyberdeck/CMakeLists.txt` + `sdkconfig.defaults` + `main/idf_component.yml` (REQ-BLE-001/003/008/010/011) | `test_ble_integration_contract.py` (modulos puros livres de stack/RTOS/UI, ABI de producao igual aos contratos, roteamento de shell e UI com as quatro teclas, ownership sem flag sombra e derivado por `state_machine::owns_input()`, notice final append antes da liberacao, task FreeRTOS dedicada e `ble_mgr_start` nao fatal, ordem regressiva connect -> controller init -> controller enable -> NimBLE, ausencia de `abort`/`ESP_ERROR_CHECK`, mutex do dispatch, task `ble_host` com stack 8192, ausencia de log com passkey/chave e de campo secreto em `bond_record`, registro em CMake/sdconfig/idf_component.yml, dependencias do alvo Makefile sobre `ble_mgr.cpp`/header e state machine, exclusao de Bluetooth Classic, rastreabilidade REQ/AC em Makefile/.gitignore/code-map/docs/READMEs) |

### Bluetooth LE: regressões entregues e rastreabilidade REQ/AC -> TEST

As regressões pós-implementação abaixo são contratos estruturais host-only. Não
abrem hardware, rádio, simulador ou Serial Automation Bridge: `test_ble_ui_timeout_contract.py`
inspeciona `process_ble_events` para garantir que `changed` seja capturado antes
de `advance_time(100)` e permaneça ativo até `render_terminal()` após o drain;
`test_ble_adv_types_contract.py` inspeciona o callback GAP e exige os cinco
tipos LE encaminhados a `scan_report_adv`, com default fail-closed. Ambos são
alvos independentes no `tests/host/keymap/Makefile` e estão explicitamente
preservados no `.gitignore`.

| Requisito | Criterio de aceite | Testes host/contratos |
| --- | --- | --- |
| `REQ-BLE-001` — BLE somente no ESP32-C6 hospedado pelo ESP32-P4 | `AC-BLE-001` | `test_ble_integration_contract.py` (adaptador como unico modulo da stack, host NimBLE com `CONFIG_BT_NIMBLE_ENABLED=y` + VHCI `CONFIG_ESP_HOSTED_NIMBLE_HCI_VHCI=y` e `CONFIG_BT_BLUEDROID_ENABLED=n`, `esp_hosted` em `main/idf_component.yml`, `CONFIG_BT_ENABLED=y` em `sdkconfig.defaults`, tokens Bluedroid `esp_ble_gap`/`esp_ble_gattc`/`esp_gap_ble` rejeitados, modulos puros sem `esp_bt`/`nimble`/`esp_hosted`) |
| `REQ-BLE-002` — shell `bluetooth search` e `bluetooth paired` | `AC-BLE-002` | `test_ble_command_parse.cpp`, `test_ble_integration_contract.py`, `test_help_unification.cpp`, `help_unification_contract.py` |
| `REQ-BLE-003` — scan assincrono e nao bloqueante | `AC-BLE-003` | `test_ble_state_machine.cpp`, `test_ble_event_dispatch.cpp`, `test_ble_integration_contract.py` (UI nao chama API de stack NimBLE; UI roteia so pela fila publica limitada `ble_mgr_enqueue_cmd` com `TickType_t` e pelo observador `ble_mgr_register_observer`; qualquer outro simbolo `ble_mgr_*` na UI e rejeitado por allow-list, sem depender de nomes privados) |
| `REQ-BLE-004` — listagem com nome e tipo (teclado, fone de ouvido, mouse, desconhecido) | `AC-BLE-004` | `test_ble_types.cpp` (`kind_from_appearance`, `kind_label`, `render`, `(unnamed)`, duplicatas por endereco) |
| `REQ-BLE-005` — navegacao Cima/Baixo, Enter e Escape | `AC-BLE-005` | `test_ble_state_machine.cpp`, `test_ble_integration_contract.py` (`cyberdeck_ble::key::up/down/enter/escape` na UI) |
| `REQ-BLE-006` — pareamento com autenticacao interativa quando necessaria | `AC-BLE-006` | `test_ble_state_machine.cpp` (passkey exibido, conferido, zerado apos submissao; confirm e numeric comparison sem segredo), `test_ble_types.cpp` (`parse_passkey`/`format_passkey`/`mask_passkey`) |
| `REQ-BLE-007` — persistencia de bonds | `AC-BLE-007` | `test_ble_store.cpp`, `test_ble_integration_contract.py` (adapter responsavel por bytes para NVS/FATFS) |
| `REQ-BLE-008` — reconexao automatica | `AC-BLE-008` | `test_ble_state_machine.cpp` (orcamento de 3 tentativas e rearme manual), `test_ble_event_dispatch.cpp` (geracao `automatic`) |
| `REQ-BLE-009` — mensagens de lista vazia, falha, timeout e cancelamento | `AC-BLE-009` | `test_ble_state_machine.cpp` (constantes `k_msg_*` como fonte unica, um texto exato por classe) |
| `REQ-BLE-010` — sem bloquear a UI e sem expor segredos | `AC-BLE-010` | `test_ble_types.cpp`, `test_ble_state_machine.cpp`, `test_ble_event_dispatch.cpp`, `test_ble_store.cpp`, `test_ble_integration_contract.py` (nenhum `ESP_LOG` com passkey/chave, `bond_record` sem campo secreto) |
| `REQ-BLE-011` — Bluetooth Classic fora do escopo | `AC-BLE-011` | `test_ble_integration_contract.py` (lista de tokens BR/EDR rejeitada em todo o diretorio da feature) |

Os seis alvos BLE exercitam agora a implementacao de producao: os modulos puros
(`cyberdeck_ble_types.cpp`, `cyberdeck_ble_state_machine.cpp`,
`cyberdeck_ble_event_dispatch.cpp`, `cyberdeck_ble_store.cpp`), o adaptador
`ble_mgr.cpp`, o roteamento de shell/UI e a linha do catalogo de ajuda foram
criados. Os contratos de `contracts/cyberdeck_ble_*.h` sao fixtures de teste:
definem a ABI e re-incluem o header de producao assim que ele existir, portanto
nenhum teste inventa API de hardware. `CONFIG_BT_ENABLED=y` em
`sdkconfig.defaults` e o registro de `ble_mgr.cpp` em
`components/cyberdeck/CMakeLists.txt` fazem parte da implementacao.

`test_ble_integration_contract.py` fixa a stack aprovada: o host BLE e NimBLE
(`nimble_port_*`, `ble_hs_cfg`, `ble_gap_disc`, `ble_gap_connect`) com HCI
transportado pelo ESP-Hosted VHCI ate o controlador do ESP32-C6, e
`CONFIG_BT_BLUEDROID_ENABLED=n` mantem o Bluedroid fora do escopo, entao as
APIs exclusivas de Bluedroid (`esp_ble_gap`, `esp_ble_gattc`, `esp_gap_ble`) sao
rejeitadas em todo o diretorio da feature. O adaptador e o unico caller da
stack: ele cria a tarefa FreeRTOS (com nome explicito em toda criacao) e uma
fila de comandos limitada por constante de compilacao. A composicao com a UI e
descrita pela superficie publica limitada — `ble_mgr_start`/`ble_mgr_stop`,
`ble_mgr_enqueue_cmd` (com `TickType_t`, para nunca bloquear o LVGL) e
`ble_mgr_register_observer`/`ble_mgr_unregister_observer` — e nao por nomes de
helpers privados, entao a regra nao fixa a implementacao interna do adaptador.

### Bateria: rastreabilidade REQ -> TEST

| Requisito | Testes host/contratos |
| --- | --- |
| `REQ-BAT-001` — percentual por tensao real `bus_voltage_mv`, janela `6000..8100` mV saturado (`100 %` = maximo desta politica) | `test_battery_contract.cpp`, `test_battery_reader_contract.py` |
| `REQ-BAT-002` — estados charging/discharging/neutral; corrente zero/indeterminada e neutral, nunca absent; ausencia somente por presenca explicita | `test_battery_contract.cpp`, `test_battery_reader_contract.py`, `test_battery_ui_contract.py` |
| `REQ-BAT-003` — neutral mantem percentual sem glyph/texto de estado; estados ativos usam um icone semantico, sem icone de nivel | `test_battery_ui_contract.py` |
| `REQ-BAT-004` — boot nao fatal e nenhum controle de carregador inventado | `test_battery_reader_contract.py`, `test_battery_ui_contract.py` |
| `REQ-BAT-005` — INA226 `0x41` e integracao task dedicada, mutex e cadencia de 1 s preservados | `test_battery_reader_contract.py` |
| `REQ-BAT-006` — documentacao e `code-map.md` rastreiam os seis requisitos e os contratos host | `test_battery_reader_contract.py`, `test_battery_ui_contract.py`, `docs/ARCHITECTURE.md`, `docs/ARCHITECTURE.pt-BR.md` |
| `REQ-BAT-007` — expander-B pin6 CHG_STAT active-low e pin7 CHG_EN | `test_battery_protection.cpp`, `test_battery_protection_contract.py` |
| `REQ-BAT-008` — battery/external/charging/absent/unknown thresholds e votos | `test_battery_protection.cpp`, `test_battery_protection_contract.py` |
| `REQ-BAT-009` — corte por tensao terminal >=8200 mV e latch 90/5 sem fonte/fail-safe (90 % = ~7890 mV) | `test_battery_protection.cpp`, `test_battery_protection_contract.py` (piso de versao 1.3.0 no formato MAJOR.MINOR.PATCH, sem pino exato) |
| `REQ-BAT-010` — NVS default/option, UI timer/snapshot, shell e ui.type | `test_battery_protection_contract.py` |
| `REQ-BAT-011` — SoC estimado por contagem de carga ancorada em OCV (`pack_capacity_mah`, `elapsed_ms`, reancoragem/slew) | `test_battery_soc.cpp`, `test_battery_soc_contract.py`, `test_battery_protection.cpp` |
| `REQ-BAT-012` — escala de corrente 300 uA/LSB (`current_ma_from_raw`) e OCV por 330 mOhm (`ocv_from_terminal_mv`) | `test_battery_contract.cpp`, `test_battery_reader_contract.py`, `test_battery_soc_contract.py` |
| `REQ-BAT-HTTP-01` — endpoint `GET /battery` read-only, LAN-only (mesma allowlist `is_local_peer`), `max_uri_handlers` derivado da tabela de rotas com rollback | `test_battery_http_contract.py` |
| `REQ-BAT-HTTP-02` — JSON schema 1 estavel, ordem fixa, apenas inteiros, <=384 B, `null` documentado, `state:"unavailable"` | `test_battery_json.cpp`, `test_battery_http_contract.py` |
| `REQ-BAT-HTTP-03` — fonte exclusivamente cacheada (`battery_protection_get_cached_policy_snapshot` + `sampled_at_us`), sem I2C/amostragem no httpd | `test_battery_http_contract.py` |
| `REQ-BAT-HTTP-04` — `/screenshot` e `/events.txt` e a ponte serial intactos | `test_battery_http_contract.py`, `test_screenshot_lifecycle_contract.py`, `test_event_projection_contract.py` |
| `REQ-BAT-HTTP-05` — guardas 405/403/503/500 e `Cache-Control: no-store`, envio unico | `test_battery_http_contract.py` |

### CI e cobertura host mensuravel

| Arquivo | Simbolos/contrato | Papel |
| --- | --- | --- |
| `.clang-format`, `.github/workflows/quality-gate.yml`, `tools/coverage_scope_guard.py`, `tests/host/keymap/test_coverage_scope_guard.py` | `quality`, guard de escopo gcovr | Gate usa clang-format 23.1.3, Ruff 0.17.1, gcovr 8.7, Bandit 1.9.4 e checkout v7.0.1 pinado por SHA; agrega testes host e build ESP-IDF 6.1. Mantém os limites globais de cobertura (80% linhas, 90% funções, 50% branches), `coverage_scope_guard.py` fail-closed e allowlist explícita dos adaptadores hardware. A exceção `cyberdeck_usb_audio_host.cpp` é estreita (um único TU de hardware, justificado no próprio guard) e coberta por `test_coverage_scope_guard.py` TEST-COV-013/014. O teste de escopo inclui `cyberdeck_serial_click_injector.cpp` no conjunto revisado (23 allowlist entries, sem alterar limiares) e mantém `cyberdeck_wifi_stop_lifecycle.cpp` e `cyberdeck_wifi_start_runner.cpp` em `REQUIRED_COVERED`; remover o TU do conjunto revisado falha o teste. TEST-COV-015 compara o conjunto `REQUIRED_COVERED` do guard com o conjunto revisado do teste (drift de um lado só falha) e TEST-COV-016 prova que allowlistar `cyberdeck_wifi_start_runner.cpp` não o esconde do gate. A formatação de `ble_mgr.cpp` valida somente faixas explícitas (incluindo pairing/reconnect) para preservar regiões legadas; ao inserir linhas nesses blocos, mantenha os intervalos alinhados. `cyberdeck_time_sync.cpp` e os shims NetDiag listados no workflow também são validados integralmente conforme clang-format 23.1.3. O step `Prepare ESP-Hosted CPU-staging` roda entre a instalação do ESP-IDF e o build: faz um `idf.py -B build-warmup reconfigure` para materializar `managed_components` (gitignored), tolera o rc apenas quando o log contém `ESP-Hosted CPU-staging is missing or changed` e o componente existe, aplica o patch, revalida com `verify` e remove `build-warmup`; o verify fail-closed do `CMakeLists.txt` permanece ativo no build real. O viewer de imagens tem cobertura própria: `clang-format --dry-run --Werror` integral dos headers/fontes/TUs do viewer (app, bmp, decode, fit, formats, jpeg, list, navigation, png, types, worker_state, view, `cyberdeck_image_source.h` e os `test_image_*`, incluindo formats/jpeg/png/navigation/capture_orientation) e `cppcheck --enable=warning,performance,portability` dos decoders novos (`cyberdeck_image_formats/jpeg/png.cpp` + `cyberdeck_image_navigation.cpp`), com `--suppress=uninitMemberVarNoCtor` restrito ao falso positivo de agregados (`extension_entry`/`chunk_walk`, inicializados em toda construção). Fontes vendorizados em `third_party/` (miniz/TJpgDec) ficam deliberadamente fora de formatação/lint; a proveniência/hashes continuam sob `test_image_decoders_contract`. Os contratos Python do viewer (`test_image_viewer_contract.py`, `test_image_stack_frame_contract.py`) são executados pelo alvo agregado `test`, que é o gate deles (clang-format/cppcheck não se aplicam a Python). Exceção explícita: o contrato novo `tests/host/keymap/test_shell_session_contract.py` também passa por `ruff format --check` e `ruff check --select F` no step de formatação (Ruff 0.17.1), além de continuar executado pelo agregado; os demais testes Python mantêm o estilo legado fora do gate de formatter. Ordem dos steps: format/lint/TSan antes do setup ESP-IDF; depois `Prepare ESP-Hosted CPU-staging` → `Verify LVGL symbol code point map` → `Build firmware` → agregado host + cobertura. O agregado roda **depois** do build porque `test_image_stack_frame_contract` é fail-closed sobre um `build/cyberdeck5.elf` atual e sobre `riscv32-esp-elf-nm`/objdump; a etapa host monta o PATH do host primeiro (sem entradas ESP-IDF/`riscv32-esp-elf`), resolve os bin dirs do toolchain tratando `idf_tools.py export` como **sondagem tolerante** (status/stderr diagnósticos, sem abortar sob `set -e`/`pipefail`), com fallback para `$IDF_TOOLS_PATH/tools`, `~/.espressif/tools` e `command -v`, e os acrescenta **depois** dos bins do host; guards fail-closed exigem `/usr/bin/as` em primeiro lugar e `riscv32-esp-elf-nm` resolvível. O ELF é exigido por caminho. Fail-closed comprovado: sem o ELF o alvo falha com `FAIL: build/cyberdeck5.elf or riscv32-esp-elf-nm not available`, e sem o toolchain o passo host aborta com `riscv32-esp-elf-nm not found after PATH setup`.

Declaracao de validacao fisica reportada pelo usuario (REQ-HW-01): foram testados
no firmware gravado `0202b2b` os cenarios de conexao Bluetooth, scan,
pareamento/reconexao e recuperacao `EALREADY`. A data e o dispositivo nao foram
registrados na declaracao; nao ha logs seriais, comandos ou capturas de tela
registrados dessa acao do usuario. Esta declaracao nao substitui a validacao
reproduzivel pelo roteiro `tests/manual/serial-bridge-validation.pt-BR.md`.

Os cinco alvos de bateria agora exercitam a implementacao de producao: o reader
continua sendo o unico proprietario da aquisicao I2C, mas app_main inicia o
adaptador de protecao e a UI consome exclusivamente o snapshot copiado desse
adaptador. O contrato puro exige neutral para corrente zero/indeterminada e
preserva percentual sem estado visual; os contratos estruturais verificam a
integracao INA226, a composicao adapter->UI sem dependencia direta do reader,
o boot nao fatal, a ausencia de controle de carregador no reader e a
rastreabilidade em documentacao/mapa. A protecao de carregamento adiciona
politica pura host-testavel, adaptador expander-B/INA226/NVS, timer UI 1 s,
comandos shell `battery protection on/off/status` e compatibilidade serial
transitiva via `ui.type`. A validacao final dos alvos fica a cargo
do reviewer.

### Indicador de energia removivel: rastreabilidade REQ/AC -> implementacao

| Requisito | Criterio de aceite | Implementacao de producao |
| --- | --- | --- |
| `REQ-BAT-UI-001` — falha de leitura de `CHG_STAT` nao congela o snapshot | `AC-BAT-UI-001` — leitura INA valida atualiza tensao, corrente, percentual e disponibilidade | `cyberdeck_battery_protection.cpp`: `state::observe` so preserva o ultimo estado seguro quando `ina_valid == false`; `snapshot.charge` publica `unknown` para leitura CHG_STAT falha |
| `REQ-BAT-UI-001` — leitura INA invalida continua sem percentual | `AC-BAT-UI-002` — nenhuma percentual e fabricado a partir de leitura invalida | `cyberdeck_battery_protection.cpp` (`state::observe`, `state::last_safe_snapshot`), `battery_protection.cpp` (`sample_and_publish`) |
| `REQ-BAT-UI-002` — precedencia de ausencia/presenca | `AC-BAT-UI-003` — `CHG_STAT` preso em low nao fabrica bateria carregando; estados e thresholds aprovados preservados | `cyberdeck_battery_protection.cpp`: `classify_state` decide `absent` (>= 8330 mV, 5 votos) antes do sinal do carregador e da corrente; `cyberdeck_battery_view.cpp`: `resolve` decide ausencia antes do sinal |
| `REQ-BAT-UI-003` — camada pura de apresentacao sem ESP/LVGL/FreeRTOS | `AC-BAT-UI-004` — mapeamento total de estado/sinal/disponibilidade/percentual para visivel, percentual e glyph semantico | `cyberdeck_battery_view.h`/`.cpp`: `power_glyph`, `input`, `presentation`, `clamp_percentage`, `from_snapshot`, `resolve` |
| `REQ-BAT-UI-004` — integracao da UI sem regra de negocio no LVGL | `AC-BAT-UI-005` — tres labels (icone, percentual e overlay), grade 30/40/30, sem acesso direto a I2C/NVS/reader | `cyberdeck_ui.cpp`: `battery_indicator_symbol` fixa o glyph, `refresh_battery_status` consome `battery_protection_get_policy_snapshot` e aplica `resolve`; `battery_protection.cpp`/`battery_protection.h` publicam o snapshot puro |
| `REQ-BAT-UI-005` — sem percentual/`CHG_STAT` e sem glyph de nivel | `AC-BAT-UI-006` — `absent` mostra apenas o glyph externo e o glyph nunca e escolhido pelo percentual | `cyberdeck_battery_view.cpp` (`show_percentage` falso em `absent`), `cyberdeck_ui.cpp` (percentual vazio quando `show_percentage == false`) |

Os alvos host desses requisitos sao criados pelo `tester` depois desta
implementacao; ate la, o contrato existente `test_battery_ui_contract.py` ainda
descreve o contrato anterior de selecao de icone dentro de
`refresh_battery_status`, e `test_battery_protection.cpp` ainda fixa o
comportamento antigo de congelamento no caminho `chg_valid == false`.
A execucao e a regressao da suite ficam a cargo do `reviewer`.

Limitacoes de hardware e de recurso que restringem o desenho acima:

- A ausencia e detectada por tensao fixa do barramento (>= 8330 mV, 5 votos),
  nao por presenca eletrica dedicada. Um `CHG_STAT` preso em low abaixo dessa
  janela ainda podeappear como carga ate a votacao de ausencia confirmar.
- `cyberdeck_font.c` embarca somente os codepoints FontAwesome `0xF067` (mais),
  `0xF068` (menos), `0xF0E7` (carga), `0xF1EB` (Wi-Fi) e `0xF240..0xF244`
  (bateria). Nao existe glyph de tomada, USB ou energia na fonte compilada, e
  regenerar a fonte esta fora do escopo: o caso de alimentacao externa sem
  bateria usa `LV_SYMBOL_MINUS` como marcador de "sem bateria".
- O pictograma de bateria e um marcador constante (`LV_SYMBOL_BATTERY_FULL`): o
  nivel pertence ao percentual numerico vizinho e nunca e derivado do glyph.

Os testes host nao substituem a validacao do hardware para LVGL, touch, I2C,
Wi-Fi real, libssh real ou endpoint HTTP. Os contratos Python inspecionam a
fonte real quando a UI nao e linkavel no host. O alvo puro de bateria linka
`battery_status.cpp` com o contrato de tensao real, enquanto os contratos
estruturais verificam o registro INA226, os estados, a integracao LVGL sem
glyph de nivel, a composicao do adaptador de protecao, o boot nao fatal e a
ausencia de controle de carregador no reader. O Makefile mantem os alvos
registrados (`test_battery_contract`, `test_battery_soc`,
`test_battery_protection`, `test_battery_view` e os quatro contratos Python) e
separa os executaveis `_bin` dos alvos publicos; a execucao fica a cargo do
reviewer.

## Comandos de validacao

### Testes host

```bash
make -C tests/host/keymap clean test
make -C tests/host/keymap verify
make -C tests/host/keymap test_wifi_audit test_wifi_audit_contract imu_sensor_contract
make -C tests/host/keymap test_wifi_audit_save test_wifi_audit_save_contract test_shell_utils
make -C tests/host/keymap test_help_unification help_unification_contract
make -C tests/host/keymap test_screen_protection test_screen_protection_contract test_shell_utils test_local_shell test_serial_ndjson_dispatch
make -C tests/host/keymap test_wifi_audit_persistence test_wifi_audit_persistence_contract
make -C tests/host/keymap test_wifi_enter_routing_contract
make -C tests/host/keymap test_cat_contract
make -C tests/host/keymap test_cat_multiline test_cat_multiline_contract
make -C tests/host/keymap test_cat_lifecycle_sanitization_contract
make -C tests/host/keymap test_cat_start_teardown_start_contract
make -C tests/host/keymap test_cat_stack_footprint_contract
make -C tests/host/keymap test_cat_worker_path_safety_contract
make -C tests/host/keymap local_shell_tokenizer_contract
make -C tests/host/keymap test_local_shell test_cat_multiline test_prompt_behavior test_boot_sequence
make -C tests/host/keymap test_serial_ndjson_dispatch test_serial_screen_dump test_serial_ui_dump_contract test_serial_cli_tolerance test_serial_sysinfo_wifi
make -C tests/host/keymap test_fs_write_dispatch test_fs_write_cli test_fs_write_contract
make -C tests/host/keymap test_battery_contract test_battery_reader_contract test_battery_ui_contract test_battery_protection test_battery_protection_contract test_battery_soc test_battery_soc_contract
make -C tests/host/keymap test_ble_types test_ble_state_machine test_ble_event_dispatch test_ble_store
make -C tests/host/keymap test_ble_command_parse test_help_unification help_unification_contract
make -C tests/host/keymap test_ble_integration_contract
```

`verify` compara os valores `LV_KEY_*` do shim com o LVGL gerenciado. Os
`test_battery_*` sao os contratos desta correcao: os alvos puros exercitam a
matematica de tensao/OCV, o SoC estimado, os estados e a protecao, enquanto os
alvos Python inspecionam a fonte real para leitura INA226, escala de corrente,
icone semantico unico, boot nao fatal e ausencia de controle de carregador. `test_battery_protection` e
`test_battery_protection_contract` exercitam a politica pura de estados e
protecao de carregamento, o adaptador expander-B/INA226/NVS, o timer UI 1 s,
os comandos shell e a compatibilidade serial transitiva. Os targets
`test_wifi_audit_contract`, `test_wifi_audit_persistence` e
`test_wifi_audit_persistence_contract` inspecionam/exercitam a implementação real
da seam injetável e permanecem registrados no Makefile; `test` executa o binário
comportamental (não apenas a compilação). O contrato
IMU continua como alvo separado e, quando falha, é identificado no final como
falha preexistente isolada, sem misturá-la com os testes desta transação.

Os seis alvos BLE exercitam agora a implementacao de producao: os modulos puros
(`cyberdeck_ble_types.cpp`, `cyberdeck_ble_state_machine.cpp`,
`cyberdeck_ble_event_dispatch.cpp`, `cyberdeck_ble_store.cpp`), o adaptador
`ble_mgr.cpp`, o roteamento de shell/UI e a linha do catalogo de ajuda foram
criados. A validacao final dos alvos fica a cargo do reviewer.

`test_wifi_audit_save` e um contrato comportamental do fluxo novo: ele
exercita os seams reais de auditoria/persistência e o parser/renderizador
host-testáveis, sem ESP-IDF ou hardware. A regressão de estado exige que
`collecting` não produza snapshot/campos, que `ready` seja renderizado uma
única vez e que `error` produza somente a linha de status; o contrato
estrutural confirma que o gate está em `process_wifi_audit` e que o comando
somente inicia a auditoria. `test_wifi_audit_save_contract` é o contrato
estrutural complementar para a parte não-linkável (comando da UI, gate de
estado/renderização, criação do diretório, GMT-3, ACK e compatibilidade do
bridge serial). `test_shell_utils` agora chama explicitamente a asserção do
parser `wifi audit save`; sua execução é parte dos testes diretamente
relacionados.

`test_screen_protection` é o contrato comportamental do seam puro: ele fixa
default/range, zero desabilitando com retenção do último positivo, round-trip
dos dois campos NVS e o limite exato do timer. `test_screen_protection_contract`
inspeciona o adaptador LVGL/BSP/NVS, o roteamento da UI, a ordem de boot e a
compatibilidade transitiva via `ui.type`, sem abrir hardware. Como a ajuda deixou
de ser uma lista literal em `cyberdeck_shell_utils.cpp`, o contrato também fixa a
linha `screen [on|off|timeout <0-1440>]` no manifesto do app de console,
exige a delegação `cyberdeck_help_text()` -> `cyberdeck_shell_help::text()`, a
presença exata da linha na fixture e o uso dessa fixture pelos dois testes
comportamentais, e exige que o alvo do Makefile declare catálogo, fixture e testes
como pré-requisitos para que nenhum deles possa ficar obsoleto em silêncio. A
implementação de produção fornece o seam puro, o adaptador LVGL/NVS e o
roteamento shell; esses contratos aguardam apenas a validação do reviewer.

### Build ESP-IDF

```bash
source ~/esp/esp-idf/export.sh
idf.py set-target esp32p4
idf.py build
```

A validação focada do backend real também pode usar `ninja -C build cyberdeck5.elf` após `source`; o binário final é regenerado por `idf.py build`/`flash`.

### Flash e monitor

```bash
idf.py -p /dev/ttyACM0 flash monitor
```

### Validacao manual

O roteiro TUI esta em `tests/manual/tui-shell-validation.pt-BR.md`.
O roteiro da ponte serial esta em
`tests/manual/serial-bridge-validation.pt-BR.md`.

## Limites e cuidados de manutencao

- Nao executar I/O bloqueante na thread LVGL, na task `sys_evt` ou em callbacks
  de timer; use os coordinators/workers existentes.
- Callbacks SSH e Wi-Fi podem ocorrer sob locks ou atravessar geracoes; use
  snapshots, ownership explicito e tokens.
- Nao aumentar buffers de stack sem investigar a origem; `event_log_latest`
  foi deliberadamente tornado incremental.
- Ao alterar valores do LVGL usados em host, atualizar o shim somente quando a
  paridade com o LVGL gerenciado for mantida.
- O endpoint `/screenshot` e restrito a peers locais, mas nao e um mecanismo de
  autenticacao.
- `managed_components/` e artefatos `build/` sao gerados pelo ESP-IDF e nao
  fazem parte do mapa detalhado de fontes da aplicacao.

## Documentacao relacionada

- `AGENTS.md`: instrucoes obrigatorias para agentes consultarem e manterem este
  mapa, incluindo a politica de busca progressiva, a consistencia de
  documentacao e limiares, a memoria de projeto como fonte derivada, a regra de
  versao liberada por tag e a exigencia de serie temporal na validacao fisica.
  Ao avancar o plano OS Tab5, sincronizar dashboard/criterios com evidencias;
  validar a paridade via `test_os_dashboard_contract`.
- `README.md` e `README.pt-BR.md`: recursos, uso do shell, Wi-Fi, SSH, comandos locais `netdiag` (status, DNS, TCP, HTTPS HEAD, resultado e cancelamento), screenshot e ponte serial.
- `docs/ARCHITECTURE.md` e `docs/ARCHITECTURE.pt-BR.md`: principios, boot, concorrencia Wi-Fi, screenshot,
  ponte serial, bateria e UI.
- `docs/OS-MATURITY-ASSESSMENT.pt-BR.md`: avaliacao analitica de maturidade
  do produto integrado pela lente de Tanenbaum, inventario real de apps,
  dependencias de boot IDF 6/SD e gatilhos de escopo; nao prescreve kernel proprio.
- `docs/OS-IMPLEMENTATION-PLAN.pt-BR.md`: plano de implementacao orientado aos
  requisitos do Tab5, com premissas, inventario de compatibilidade,
  criterios OS-TAB5-01..08, baseline/otimizacao mensurada, fases e gates.
- `docs/OS-IMPLEMENTATION-DASHBOARD.html`: dashboard offline do plano; sem
  dependencias externas, mostra progresso geral, por fase, por recorte de
  requisitos e por criterios de aceite.
- `docs/OS-PHASE5-RELEASE-GATE.pt-BR.md`: registro de gates de release da
  Fase 5; exige versao/identidade da imagem, testes, build e verificacao no
  Tab5 por fluxo funcional afetado. Distingue uso pessoal aceito, gates
  tecnicos restantes da Fase 3, candidata `1.7.0` e tag ainda nao criada.
- `tests/host/keymap/test_os_dashboard_contract.py`: contrato do dashboard
  contra as fases/checkboxes/criterios do plano e links HTML relativos.
- `docs/OS-TAB5-REQUIREMENTS.pt-BR.md`: baseline documental concluido da Fase 1 para
  boot/recovery, console, Serial-JTAG, conectividade, apps compiladas, hardware,
  SD e poweroff; rastreia
  `test_boot_sequence`, `test_recovery_policy`, `test_app_runtime`, `test_shell_app`,
  testes de rede/BLE/editor/netdiag/player e roteiro manual. Aceite no
  dispositivo permanece pendente.
- `tests/host/keymap/test_app_runtime.cpp` cobre adicionalmente
  OS-TAB5-BOOT-02: `start_all()` tenta demo e serial, inicia shell pela
  dependencia do serial e nao inicia editor foreground independente.
- `tests/manual/tui-shell-validation.pt-BR.md`: validacao no dispositivo.
- `docs/WIFI.md`: fluxos Wi-Fi, incluindo auditoria local e salvamento explícito
  da rede conectada.
- Bluetooth LE: `bluetooth search` e `bluetooth paired` sao as duas entradas de
  terminal; Bluetooth e a 7ª entrada do catalogo em
  `components/cyberdeck/include/apps/shell/cyberdeck_shell_help.h`.
- `tests/manual/serial-bridge-validation.pt-BR.md`: validacao da ponte
  USB Serial-JTAG no dispositivo.
- `tools/cyberdeck_cli.py`: cliente NDJSON host da ponte serial.
- `components/cyberdeck/CMakeLists.txt`: lista definitiva dos fontes compilados.
- `tests/host/keymap/Makefile`: lista definitiva dos testes e fontes puros.
- `docs/agent-state/`: notas de trabalho por papel. Cada subdiretorio
  `docs/agent-state/<task>/` e area local, coberta por `docs/agent-state/*/` no
  `.gitignore`; novos arquivos ali ficam ignorados por padrao e exigem
  `git add -f` para inclusao explicita. Os registros
  consolidados `docs/agent-state/<task>.md` ficam no nivel superior, nao
  correspondem a essa regra e continuam rastreaveis. Arquivos ja versionados
  dentro dos subdiretorios continuam no indice, porque ignorar nao desrastreia;
  retira-los exigiria `git rm --cached` e decisao explicita.

## Rastreabilidade de logging do time sync

`tests/host/keymap/test_time_sync.cpp` inclui as regressões TEST-TIMELOG-04 para
backpressure retentável e TEST-TIMELOG-08 para timeout de ACK sem retry ou
duplicação; `test_time_sync_contract.py` verifica o adaptador real, append/fsync
e retry bounded. A matriz completa REQ-TIMELOG-01..04 e os passos
Serial-JTAG estão em `tests/host/keymap/time_sync_traceability.md` e
`tests/manual/serial-bridge-validation.pt-BR.md`.
