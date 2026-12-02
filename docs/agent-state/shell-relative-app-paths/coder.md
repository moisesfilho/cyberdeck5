# coder - shell-relative-app-paths

- Role: coder
- Updated: 2026-11-10 19:06 -03:00
- Code state: `HEAD dcf0877a7461e0b3082492307f92061787f45b3e`; `git diff | sha256sum` =
  `a52d9535c524b35b1dcb61fa517ef371c2e03a2a0ff6dbda8246c906b3d47207` (worktree sujo,
  apenas `.github/workflows/quality-gate.yml`, `code-map.md` e
  `tests/host/keymap/test_shell_session_contract.py` + `?? docs/agent-state/shell-relative-app-paths/`);
  binário `build/cyberdeck5.bin` 1.19.0 do snapshot `940bee7` (não recompilado nesta rodada)

## Dispatch objective

Implementar apenas REQ-REL-01..09 e os cenários aprovados na nota do tester: resolver no
shell o operando relativo de arquivo de comandos de app antes de `runtime.execute_line`,
preservando a linha digitada, caminhos absolutos, `.`/`..`, `edit save`/`save as`, comandos
locais/SSH/parser legado e a política fixa `/data` do editor. Saída: implementação mínima +
testes focados verdes ou blocker concreto; sem suíte ampla, build amplo ou flash.

## Work done

Implementação no shell session (bloco puro no namespace anônimo + wiring em `execute_line`),
texto de help do manifesto `image`, goldens de help e cenários novos em `test_shell_session`.
Detalhes e pendências nas seções abaixo.

## Evidence

Lista completa de comandos/resultados no estado final: entrada de 2026-11-10 17:02 em
`## Updates`. Abaixo, a evidência do primeiro ciclo (mantida como histórico).

- `make -C tests/host/keymap test_shell_session` | exit 0 | `298 checks, 0 failures` |
  2026-11-10 16:5x -03:00.
- Mutação de sensibilidade (whitelist de `image` desligada) | exit 2 | `298 checks, 9 failures`
  | evidência de que os testes dependem da reescrita; arquivo restaurado em seguida.
- `make -C tests/host/keymap test_shell_help` | exit 0 | `249 checks, 0 failures`.
- `make -C tests/host/keymap test_shell_help_contract` | exit 0 | PASS 8 mutações rejeitadas.
- Não executados nesta etapa: contratos `test_image_*`, `git diff --check`, build ESP-IDF,
  suíte ampla/cobertura, flash.

## Decisions and assumptions

- Reescrita em `dispatched`, usada **somente** em `runtime.execute_line`; echo/log/history/
  help/cat/shell local/poweroff/SSH/parser legado continuam na linha digitada (DEC-REL-01..03).
- Whitelist explícita: `image` sempre; `edit` só com cwd exatamente `/data` (DEC-REL-05);
  `edit save` é subcomando reservado e nunca é tratado como arquivo.
- Operando relativo "simples": sem componente vazio, `.` ou `..`; qualquer desvio é
  pass-through (DEC-REL-07/08). Resolução lexical via `cyberdeck_vfs_namespace::resolve`
  + `is_filesystem_backend` (DEC-REL-09).
- `k_runtime_max_line_bytes = 256` local espelha o limite privado do runtime; a divergência é
  pegada pelo par de fixtures exatas (256 reescreve, 257 faz pass-through).
- `edit` mantém a mensagem `edit: path required` no app inalterado; o shell só garante que a
  linha chega sem reescrita.

## Pending and risks

- Validação física no Tab5 (cwd real, FATFS sem symlink, teclado real, `image <rel>` fim-a-fim)
  permanece pendente; firmware 1.19.0 (sha256 `b1cf29de…`) está compilado e é o binário a gravar.
- Suíte agregada/cobertura e scope guard seguem com o reviewer; nenhum build limpo
  (`rm -rf build`) foi feito nesta etapa — a build foi incremental sobre o `build/` existente.
- Revisão independente do tester sobre a cobertura REL já ocorreu; resta o gate final do
  reviewer sobre o state atual.
- Débito adjacente fora de escopo (não alterado): Tab completion não completa operandos de
  `image`/`edit` (`kPathCommands` cobre só comandos locais).

## References

- `components/cyberdeck/src/apps/shell/cyberdeck_shell_session.cpp`
- `components/cyberdeck/src/apps/image/cyberdeck_image_app.cpp`
- `tests/host/keymap/test_shell_session.cpp`, `test_shell_help.cpp`,
  `test_shell_help_contract.py`
- Notas da tarefa: `planner.md`, `tester.md`

## Updates

### 2026-11-10 17:13 -03:00 - firmware 1.19.0 compilado e `test_image_stack_frame_contract` verde

- Fact: estado de código inalterado `HEAD 5a4c4e69661478056f572b7990a2f8d9bfbb96fa`; `git diff |
  sha256sum` = `3a87e2f818033de76ca052d0186f9275451a8114218cfe0255d1b5b2506337d5`;
  `git diff --check` exit 0. Nenhum arquivo de produção/teste/versão mudou nesta rodada.
- Toolchain: `source ~/esp/esp-idf/export.sh` | exit 0 | `idf.py --version` = **ESP-IDF v6.1**;
  `riscv32-esp-elf-gcc` esp-15.2.0_20251204 (o env do shell não tinha `IDF_PATH`; export
  aplicado na própria chamada). `sdkconfig` com `CONFIG_IDF_TARGET="esp32p4"`, `version.txt`
  1.19.0.
- Evidence (build): `idf.py build` | exit 0 | `Project build complete`; `cyberdeck5.bin` =
  `0x2ace70` bytes, menor partição de app `0x400000`, **0x153190 (33%) livres**; 1 warning de
  link pré-existente do libssh (`kill is not implemented`), nenhum warning novo de código do
  projeto. Log em `/tmp/opencode/idf_build_1.19.0.log`. Build incremental (14 passos de ninja
  sobre o `build/` existente), não uma build limpa.
- Artefatos: `build/cyberdeck5.bin` 2.805.360 B sha256
  `b1cf29de11043b337c136e07e63a168bdf8754e5db8e4599592f1f411b068263`;
  `build/cyberdeck5.elf` sha256 `f1451e9807e41b87f15755f797fd947d89bd126bc65227fc5441f43257a67df1`;
  mtime 17:13:23. `esp_app_desc_t` extraído do binário: magic `3254cdab`, project `cyberdeck5`,
  version **1.19.0** — firmware corresponde à versão e ao state acima.
- Evidence (teste que dependia do ELF): `make -C tests/host/keymap test_image_stack_frame_contract`
  | exit 0 | `test_image_stack_frame_contract: 0 failures` | 17:13 -03:00; frames reportados
  (p.ex. `run_job=800B`, `decode_png=784B`, `publish=368B`) e `elf miniz binding: vendored
  inflater linked, no ROM tinfl_decompress`. Log em `/tmp/opencode/stack_contract.log`.
  Isso encerra o blocker "stale build/cyberdeck5.elf" registrado em 17:02.
- Fact: **nenhum flash foi executado**. Firmware está pronto para a validação física aprovada
  (cwd real + `image <rel>` no Tab5), que segue com o operador/reviewer.
- Supersedes or discards: fecha o pendente "test_image_stack_frame_contract exit 2 por ELF
  obsoleto" e o item de Pending sobre `idf.py build`; mantém pendente a validação no
  dispositivo (não executada aqui).

### 2026-11-10 17:11 -03:00 - faixa de IDs do code-map completa (NEG-REL-18 e 33)

- Fact: estado atual `HEAD 5a4c4e69661478056f572b7990a2f8d9bfbb96fa`; `git diff | sha256sum` =
  `3a87e2f818033de76ca052d0186f9275451a8114218cfe0255d1b5b2506337d5`; `git diff --check`
  exit 0.
- Fact (achado do reviewer development): a enumeração da matriz em `code-map.md` pulava
  `NEG-REL-18` e `NEG-REL-33`. Fonte conferida no alvo: `test_shell_session.cpp:733`
  (`NEG-REL-18: the rewrite keeps the lexical path and never the symlink target`) e
  `:881` (`NEG-REL-33: the save-as confirmation keeps its literal arguments`). Faixa agora:
  `POS-REL-01..11` e `NEG-REL-01..17 (incl. 05/09b/10b/16), 18, 19, 20..24 (incl. 20b),
  26..32, 33, 34..41`, com a descrição de rastreabilidade citando symlink de arquivo (18),
  `cd` por symlink (19) e save-as confirm (33).
- Fact: nenhuma mudança em produção, testes, versão, build ou flash nesta rodada; só a
  descrição/faixa de IDs no `code-map.md`.
- Evidence: `git diff --check` | exit 0 | 17:11 -03:00; conferência por `grep -n` dos dois IDs no
  `test_shell_session.cpp` e da faixa gravada na linha da matriz. Testes não reexecutados
  (nenhum artefato de código/teste mudou nesta rodada).
- Supersedes or discards: substitui a faixa de IDs registrada nas entradas de 17:02 e 17:08
  (que omitiam 18 e 33); fecha o achado do reviewer development.

### 2026-11-10 17:08 -03:00 - defeito Low do help corrigido (absoluto x relativo) e faixa de IDs no code-map

- Fact: estado atual `HEAD 5a4c4e69661478056f572b7990a2f8d9bfbb96fa`; `git diff | sha256sum` =
  `85830981f6d21f165a1a801fa6471987465b6b3c3a37b81f10d162ca04f6b268`; `git diff --check`
  exit 0.
- Fact (correção do defeito reportado pelo tester): o texto do parâmetro `image <path>` deixou de
  restringir `/data`/`/system` ao caminho absoluto. Novo texto, idêntico no manifesto e nos dois
  oráculos: `path: absolute .bmp/.jpg/.jpeg/.png inside the virtual namespace; a single relative
  operand resolves from the shell cwd (only /data or /system); left/right browses the same
  directory; Esc closes`. Arquivos: `components/cyberdeck/src/apps/image/cyberdeck_image_app.cpp`
  (manifesto), `tests/host/keymap/test_shell_help.cpp` (fixture + golden `TEST-IMG-HELP-02`),
  `tests/host/keymap/test_shell_help_contract.py` (`IMAGE_USAGE`).
- Fact (débito de documentação): a linha da matriz em `code-map.md` agora enumera
  `POS-REL-01..11` e `NEG-REL-01..17 (incl. 05/09b/10b/16), 19, 20..24 (incl. 20b), 26..32,
  34..41`, com os 319 checks do alvo.
- Evidence (estado final, 17:08 -03:00):
  `make -C tests/host/keymap test_shell_help` | exit 0 | `249 checks, 0 failures`;
  `make -C tests/host/keymap test_shell_help_contract` | exit 0 | PASS (fixture/real manifests) +
  `8 mutations rejected`;
  `make -C tests/host/keymap test_shell_session` | exit 0 | `319 checks, 0 failures` (inclui os
  cenários do tester POS-REL-11 e NEG-REL-09b/10b/20b);
  `make -C tests/host/keymap test_image_viewer_contract` | exit 0 | `0 failures`;
  `git diff --check` | exit 0. Nenhum build, suíte ampla ou flash nesta etapa.
- Fact: nenhuma mudança de comportamento, de shell session, de teste do tester ou de versão nesta
  rodada; só texto de help, oráculos correspondentes e a faixa de IDs do code-map.
- Supersedes or discards: fecha o item "DEFEITO Low (help do manifesto)" e o débito "IDs
  POS-REL-11/NEG-REL-09b,10b,20b ausentes" abertos na nota do tester; substitui o texto de help
  registrado na entrada de 17:02 (que dizia `under /data or /system`).

### 2026-11-10 17:02 -03:00 - implementação completa (documentação, versão e cenários faltantes)

- Fact: estado atual `HEAD 5a4c4e69661478056f572b7990a2f8d9bfbb96fa`; `git diff | sha256sum` =
  `f687eab7a23cfb86076a5d1b0edc3cf637b52470d8e697a54ad26c2597d692fe`; 12 arquivos
  modificados + `?? docs/agent-state/shell-relative-app-paths/`; `git diff --check` exit 0.
- Fact: cenários antes pendentes agora cobertos em `test_shell_session.cpp` (306 checks, 0
  falhas): NEG-REL-18 (symlink de arquivo em `/data`: a reescrita mantém `/data/link.bmp` e
  nunca o alvo), NEG-REL-19 (o shell local recusa `cd` por symlink — asserção cobre essa
  recusa; o ramo de cwd symlink não é alcançável pela sessão), NEG-REL-32 (`edit` sem operando
  chega sem reescrita; a mensagem `edit: path required` pertence ao app não alterado),
  NEG-REL-38 (`image help` resolve na sessão e o app não executa) e NEG-REL-39 (`poweroff -h`
  mantém o bloco pinado; `poweroff` mantém o prompt de confirmação y exato).
- Fact: testes focados no estado final — `test_shell_session` 306/0; `test_shell_help` 249/0;
  `test_shell_help_contract` exit 0 (PASS, 8 mutações); `test_image_viewer_contract` exit 0;
  `test_image_decoders_contract` 212/0; `test_editor_runtime_contract` exit 0;
  `test_app_runtime` exit 0 (226 checks); `test_console_dispatch` 28/0; `git diff --check`
  exit 0.
- Fact: `test_image_stack_frame_contract` exit 2 — falha esperada de ELF obsoleto
  (`stale build/cyberdeck5.elf: newer sources cyberdeck_image_app.cpp`). Não rodei build
  amplo por desenho; o gate precisa de `idf.py build` atualizado (reviewer).
- Fact: documentação atualizada — `README.md`/`README.pt-BR.md` (bullet do `image` sem
  "absoluto" e parágrafo do editor com a política `/data`), `docs/ARCHITECTURE.md` e
  `.pt-BR.md` (responsabilidade da reescrita na sessão), `tests/manual/image-viewer-validation.pt-BR.md`
  (A1c/A1d relativos e A2 com cwd `/`), `code-map.md` (célula da sessão com `expand_app_file_operand`,
  linha nova na matriz produção→testes e header do Tab marcado como entrega histórica).
- Fact: `version.txt` 1.18.2 → **1.19.0** (mudança direta de firmware/base = MINOR);
  nenhuma tag `v*` existe no repositório e nenhuma foi criada; nenhum MAJOR tocado. Varredura de
  `1.18.2` só encontra notas de outros papéis (não editadas) e o header histórico do code-map,
  agora explícito.
- Assumptions: o help do manifesto `image` mudou de texto (não de comportamento), então a
  versão do app `cyberdeck.image_viewer` permanece 1.0.3 e o `api_version` não muda; a mudança
  de versão fica só no firmware.
- Supersedes or discards: fecha "documentação/versão/code-map pendentes" e os cenários
  listados como pendentes no checkpoint de 17:00; `test_shell_app_path_contract.py` citado no
  comentário do código foi descartado — o comentário agora referencia as fixtures de
  `test_shell_session`.

### 2026-11-10 17:00 -03:00 - checkpoint de implementação parcial

- Fact: código do shell session + help/manifesto + testes comportamentais e goldens
  implementados; `test_shell_session` 298/0, `test_shell_help` 249/0 e
  `test_shell_help_contract` PASS com o estado `HEAD 5a4c4e6`/diff
  `bee6f0e087c3b4d3a6a8f69e98df5c8764940a2f861b10cfcda675d07dff120d`.
- Fact: documentação, `code-map.md`, `version.txt`, contratos de imagem e cenários de symlink
  pendentes; suíte ampla, build e flash não executados por desenho.
- Supersedes or discards: none.

### 2026-11-10 18:35 -03:00 - reset pós-reaprovação: implementação root-SD concluída; checkpoint

- **Reset e hipótese superseded.** Sessão nova após reaprovação do plano com o escopo
  corrigido (`cd /imagens; image a.jpg`). Descarta a conclusão da v1 de que restringir a
  reescrita aos backends `/data|/system` atendia todo cwd do shell; com ela caem
  `NEG-REL-11` (v1) e o texto de help "only /data or /system". Permanecem válidos
  `A-REL-01` (`.`/`..` pass-through), `A-REL-02` (`edit` só em `/data`) e o restante da
  matriz v1 não citado. Ferramenta MCP `note_coder_append` indisponível neste harness →
  append manual conforme fallback do template.
- Snapshot aferido: `date` 2026-11-10 18:35 -03:00; `git rev-parse HEAD` =
  `940bee76e6b790bd2a3b7558f126f80835a3dccd` (branch `develop`); `git diff | sha256sum` =
  `a0a50488e42666d88ec544367ae71e51d64317ce390494b63812296854a6c0f0`; `git tag --list` = 0
  tags; `version.txt` 1.19.0 (sem bump: mudança funcional compartilha o MINOR enquanto não
  houver tag `v1.19.0`).
- Implementado em `cyberdeck_shell_session.cpp`: `expand_app_file_operand` com dois ramos
  escolhidos pelo primeiro componente do cwd — `data`/`system` mantêm
  `cyberdeck_vfs_namespace::resolve` + backend de filesystem (16/64/256 preservados);
  `apps`/`tmp`/`dev` pass-through; qualquer outro diretório real (inclui `/`) usa
  `expand_under_sd_root` (composição lexical, recusa de `apps|tmp|dev|sdcard` como 1º
  componente do composto, componente 1..255 sem `\`, orçamento `operand_start + resolved
  <= 256`). `install_operand` centraliza o orçamento. Sem I/O na TU; `edit` só `/data`;
  echo/log/history/SSH/parser legado seguem na linha digitada.
- Help do manifesto `image` e os dois oráculos (`test_shell_help.cpp`,
  `test_shell_help_contract.py`) atualizados para "including / and any real SD directory".
- Testes: `test_shell_session.cpp` com POS/NEG-REL2 (v2) e `NEG-REL-11` substituído;
  `test_local_shell.cpp` com `test_top_level_image_targets`; novo
  `test_shell_session_contract.py` (sem I/O na TU + dois ramos, 9 mutações) fiado no
  Makefile (`.PHONY`, regra, agregado `test`).
- Evidence (focused, 18:2x -03:00): `test_shell_session` exit 0 (370/0);
  `test_local_shell` exit 0 (1138 checks, 0 FAIL); `test_shell_help` 249/0;
  `test_shell_help_contract` exit 0 (8 mutações); `test_shell_session_contract` exit 0
  (9 mutações); `test_console_dispatch` 28/0; `test_image_viewer_contract` exit 0;
  `test_editor_runtime_contract` exit 0; `test_image_list` 1247/0.
- Sensibilidade: worktree destacado em `940bee76` + este mesmo `test_shell_session.cpp` →
  exit 2, 370 checks / **23 failures** (POS-REL2-01..04/07..18, NEG-REL2-19/27/33/36);
  worktree removido; HEAD base não alterado.
- Pendente neste checkpoint: `docs/ARCHITECTURE.md` (parágrafo ainda em PT/escopo antigo),
  `tests/manual/image-viewer-validation.pt-BR.md` (A1d/A2 + passo `/imagens`),
  `code-map.md` (linha shell/session + contagem `test_local_shell`), varredura de
  declarações stale do escopo antigo, `git diff --check` e reexecução dos focados após essas
  edições. Sem suíte ampla, build, CI ou flash.
- Supersedes or discards: substitui o estado "1.18.2/1.19.0 + ramo só `/data|/system`" das
  entradas anteriores desta nota; `NEG-REL-11` v1 e o texto "only /data or /system" ficam
  descartados.

### 2026-11-10 18:36 -03:00 - pendências de documentação fechadas; focados revalidados

- Snapshot final desta etapa: `HEAD 940bee76e6b790bd2a3b7558f126f80835a3dccd` (`develop`),
  `git diff | sha256sum` = `db8da5da27d15ec3903a6da6564af1fa3778ca86717085232dbb0adf488b6b6c`,
  13 arquivos versionados modificados (+ novo `test_shell_session_contract.py` e o diretório
  `docs/agent-state/` não rastreado); `git tag --list` = 0 tags; `version.txt` **1.19.0 sem
  bump**.
- Hashes das fontes desta entrega: `cyberdeck_shell_session.cpp`
  `74c7e232762acbe654a8293e99e1a760e5ae2d30b011fe9fd79d4623fa7a6d87`,
  `test_shell_session.cpp` `f63cf6eb0075418dc664267d123d0074efc70d4f410c620bff6a04eb2835677e`,
  `test_local_shell.cpp` `bcba6a2c72f9875753706ea7b9379ef9eeba78d18ee8edd3a290422ea1b00917`,
  `test_shell_session_contract.py` `11fb03ca24b450ebc4f4db8d2514860a2b1a89060d66cdca8ac11abb8a8d89d0`.
- Docs fechadas: `docs/ARCHITECTURE.md` — o arquivo é **misto** (título e blocos em PT com
  bullets em EN); editei o parágrafo existente no idioma em que já estava (PT), sem tradução
  lateral, descrevendo os dois ramos. `docs/ARCHITECTURE.pt-BR.md` idem. Manual
  `image-viewer-validation.pt-BR.md`: A1d deixa de esperar caminho inválido em `/`, A2 passa a
  abrir `/fotos/a.bmp`, novo A1e com `cd /imagens` + `image a.bmp`, e fixture `/imagens/` na
  preparação. `code-map.md`: matriz shell/session reescrita (dois ramos, IDs v1 + REL2,
  `test_shell_session_contract.py`, `test_top_level_image_targets`) e contagem de
  `test_local_shell` 1122 → 1138.
- README: confirmado que só restam menções a `/data` para a política do **editor** (`edit`),
  que continua fixa; nenhuma declaração de que `image` relativo se limita a `/data|/system`.
  Varredura `grep -rn 'only /data or /system'` (excluindo `build/`, `.git/`, `agent-state/`)
  = 0 ocorrências.
- Evidence final (18:35–18:36 -03:00, todos exit 0): `git diff --check`; `python3 -m
  py_compile` dos dois contratos Python; `test_shell_session` 370/0; `test_local_shell`
  (`PASS: 1138 checks`, 0 FAIL); `test_shell_help` 249/0; `test_shell_help_contract` PASS
  (8 mutações); `test_shell_session_contract` PASS (9 mutações); `test_console_dispatch`
  28/0; `test_image_viewer_contract` exit 0; `test_editor_runtime_contract` exit 0;
  `test_image_list` 1247/0. Logs em `/tmp/opencode/rel2_*.log`.
- Sensibilidade mantida da entrada anterior: mesmo `test_shell_session.cpp` no worktree
  destacado de `940bee76` → 370 checks / 23 failures (POS-REL2-01..04/07..18,
  NEG-REL2-19/27/33/36), worktree removido e HEAD base intacto.
- Não executados por desenho: suíte ampla/`make test`, cobertura/scope guard, `idf.py build`,
  CI, flash. `test_incremental_final_contract` não rodado de forma focada (exige
  `make test-build`, que compila toda a suíte host); o delta no Makefile é só um alvo Python
  a mais em `.PHONY`/agregado, sem `_bin`, então não altera as asserções de BINS/clean.
- `clang-format` não cobre esses TUs no workflow (verificado: `quality-gate.yml` não lista
  `cyberdeck_shell_session.cpp`, `test_shell_session.cpp` nem `test_local_shell.cpp`); a
  divergência de estilo observada pelo reviewer em faixas da sessão permanece débito
  adjacente, fora deste dispatch.
- Pendente para a próxima etapa (não bloqueia a revisão independente do tester): build
  ESP-IDF para gerar o binário 1.19.0 com o novo comportamento e rederivar o SHA-256 (o
  binário físico anterior tem outro hash e não representa este código), validação física
  D1–D9 (`cd /imagens; image a.jpg` abre; `/` + `fotos/a.bmp`; metadata/alias recusados;
  uptime monotônico) e gates amplos com o `reviewer`.
- Supersedes or discards: fecha as pendências de documentação/`git diff --check`/reexecução
  registradas no checkpoint de 18:35; nada do comportamento implementado foi reaberto.

### 2026-11-10 18:46 -03:00 - achado blocking REQ-REL-05/NEG-REL2-22 corrigido (orçamento do sufixo)

- Snapshot: `HEAD 940bee76e6b790bd2a3b7558f126f80835a3dccd` (`develop`);
  `git diff | sha256sum` = `21cd97d32fc8b66edeac80d8af64d3597bcfcdafec56e86750ac172468197a11`;
  `git diff --check` exit 0; `version.txt` 1.19.0, 0 tags (sem bump). Hashes das fontes
  alteradas nesta correção: `cyberdeck_shell_session.cpp`
  `563c1e997987ddac8c5860f30d6ca07da471434087e42624e175b72b3a9e73ef`, `test_shell_session.cpp`
  `a62701edbc3c12b71ef28bf0ba144789843e6cdf45fb2c3ff50f25d0cb953aa7`,
  `test_shell_session_contract.py`
  `95ce366f34b96e91a3d8a8ec4c24df63979bbbbf3ca8379abf8fe71d9bfdf270`.
- Defeito confirmado (blocking): `install_operand` orçava só `operand_start + resolved.size()` e
  **descartava** o sufixo digitado. Um sufixo de 1 byte em cwd `/imagens` com operando de 241 B
  dava linha final de 257 B: o helper aceitava e o runtime degradava para
  `unknown command; type help` (ou, na variante que só preserve o sufixo, a linha final
  passava do teto).
- Correção mínima (sem tocar docs/escopo): `install_operand` agora recebe `operand_end`, conta
  `operand_start + resolved.size() + (line.size() - operand_end)` e **preserva** o sufixo
  digitado no lugar de descartá-lo (`rewritten.append(line.data() + operand_end, suffix)`);
  acima de 256 B é pass-through, nunca truncamento. `expand_in_vfs_namespace` e
  `expand_under_sd_root` propagam `operand_end`.
- Regressão nova em `test_shell_session.cpp` (bloco do orçamento root-SD): POS-REL2-13b
  (prefixo 6 + `/imagens/` 9 + 240 B + 1 B de sufixo = exatamente 256 → reescreve e despacha)
  e NEG-REL2-22b (mesma conta com 241 B = 257 → pass-through, operando literal preservado e
  **sem** `unknown command`). Falhou antes da correção (exit 2, `expected: <operando>
  actual: /imagens/<operando>`), passa depois.
- `test_shell_session_contract.py`: atualizei apenas os fragmentos estruturais exigidos
  (chamadas com `operand_end`, `suffix`, orçamento com sufixo e o append do sufixo) e a
  docstring do orçamento final. Observação de proveniência: entre meus appends o arquivo
  recebeu endurecimento de outro papel (checagem de chamadas não qualificadas via
  `FORBIDDEN_CALLS`, 10 mutações); **preservei** esse conteúdo e não o reescrevi.
- Evidence (18:44–18:46 -03:00, todos exit 0): `make -C tests/host/keymap test_shell_session`
  → `shell session: 375 checks, 0 failures`; `test_shell_session_contract` →
  `PASS: shell session structural contract (10 mutations rejected)`; `git diff --check` exit 0.
  Sensibilidade por mutação temporária na TU (backup `/tmp/opencode/session_rel2.bak`,
  restaurado com `sha256sum -c` OK): orçamento voltando a ignorar o sufixo ⇒ exit 2 com
  `FAIL: NEG-REL2-22b: a final line of 257 bytes is passed through, never truncated` e
  `FAIL: NEG-REL2-22b: the oversized expansion never degrades to unknown command`.
- Não executados: demais focados (não afetados; `test_local_shell`/help/contracts seguem
  verdes do estado anterior), suíte ampla, cobertura, `idf.py build`, CI, flash.
- Pendente: build ESP-IDF para rederivar o binário 1.19.0 com este código, validação física
  D1–D9 e gates amplos do `reviewer`.
- Supersedes or discards: corrige o orçamento e a preservação de sufixo registrados na
  implementação de 18:35/18:36; nenhum outro cenário foi alterado.

### 2026-11-10 18:50 -03:00 - binário 1.19.0 buildado (ESP32-P4) e stack contract verde; sem flash

- Snapshot do código: `HEAD 940bee76e6b790bd2a3b7558f126f80835a3dccd` (`develop`);
  `git diff | sha256sum` = `21cd97d32fc8b66edeac80d8af64d3597bcfcdafec56e86750ac172468197a11`
  (mesmo hash da correção de sufixo em 18:46; os artefatos de build são ignorados pelo git);
  `version.txt` 1.19.0, 0 tags.
- Toolchain: `source ~/esp/esp-idf/export.sh` exit 0; `idf.py --version` = **ESP-IDF v6.1**;
  alvo `esp32p4` (sdkconfig já existente, build incremental).
- Build: `idf.py build` | exit 0 | `Project build complete` | 18:50 -03:00. Log em
  `/tmp/opencode/rel2_idf_build.log`; único warning é o pré-existente do libssh
  (`kill is not implemented and will always fail`), nenhum warning novo do projeto.
- Artefatos: `build/cyberdeck5.bin` **2.806.416 B (0x2ad290)**, menor partição de app
  0x400000, **0x152d70 (33%) livres**, sha256
  `d6145cf5d88cd2404b9db4d96bd684e75f7e2d168d08fd74f008e14ad170d75e`;
  `build/cyberdeck5.elf` sha256
  `dcd3f20c42ad238877eb989c84efea0d4a90027a54f7c4d8b7ae74f0e49fc83a`; mtime 18:50:09 -03:00.
- Descritor embutido conferido no `.bin` (offset 0x20): magic `0xabcd5432`, project
  **cyberdeck5**, version **1.19.0**, idf_ver **v6.1**, `app_elf_sha256`
  `dcd3f20c42ad238877eb989c84efea0d4a90027a54f7c4d8b7ae74f0e49fc83a` — idêntico ao SHA-256
  do `build/cyberdeck5.elf`, logo o binário corresponde a este código/versão.
- `make -C tests/host/keymap test_image_stack_frame_contract` | exit 0 |
  `test_image_stack_frame_contract: 0 failures` | 18:50 -03:00; frames reportados
  (`run_job=800B`, `decode_png=784B`, `publish=368B`, `navigate=448B`) e
  `elf miniz binding: vendored inflater linked, no ROM tinfl_decompress`. Log em
  `/tmp/opencode/rel2_stack_contract.log`.
- `git diff --check` | exit 0 | 18:50 -03:00.
- **Nenhum flash executado** e nenhuma ação em ambiente físico. Não rodados: suíte ampla,
  cobertura/scope guard, CI.
- Pendente: validação física no Tab5 com este binário (D1–D9: `cd /imagens; image a.jpg`,
  `/` + `fotos/a.bmp`, metadata/alias recusados, uptime monotônico) e gates amplos do
  `reviewer` antes do aceite.
- Supersedes or discards: substitui o pendente "build ESP-IDF para rederivar o binário" das
  entradas de 18:36/18:46; o hash do binário anterior de 1.19.0 não representa este código.

### 2026-11-10 19:06 -03:00 - rastreabilidade REQ-REL-01..12/375 checks e contrato Python no Quality Gate

- Fact: snapshot `HEAD dcf0877a7461e0b3082492307f92061787f45b3e`; `git diff | sha256sum` =
  `a52d9535c524b35b1dcb61fa517ef371c2e03a2a0ff6dbda8246c906b3d47207`; 3 arquivos modificados
  (workflow, `code-map.md`, contrato Python) + `?? docs/agent-state/shell-relative-app-paths/`;
  nenhuma mudança em produção, em teste comportamental, versão ou build.
- Fact: `code-map.md:2615` deixou de descrever a entrega anterior (`data|system` como escopo
  único, REQ-REL-01..09). A célula agora registra REQ-REL-01..12, resolução 100% lexical na
  task de UI, os dois ramos do `expand_app_file_operand` — VFS (`data`/`system` via
  `cyberdeck_vfs_namespace::resolve`, backend de filesystem, tetos 16/64) e root-SD (qualquer
  diretório real, inclusive `/`, `/imagens`, `/fotos`, `/data2`, recusando metadata
  `apps`/`tmp`/`dev` e o alias `sdcard` no primeiro componente, componente 1..255 sem `\`, sem
  tetos do VFS) — e o `install_operand` que preserva prefixo/sufixo e recusa acima de 256 em vez
  de truncar.
- Fact: matriz `code-map.md:3489` passou de `REQ-REL2-01..12 / REQ-REL-01..09` para
  `REQ-REL-01..12` e de `370 checks` para `375 checks`; contagem reconferida na fonte com
  `make -C tests/host/keymap test_shell_session` → `375 checks, 0 failures` (19:03 -03:00).
- Fact: `code-map.md:3599` (célula do Quality Gate) foi atualizada para registrar a exceção
  explícita: `test_shell_session_contract.py` passa por `ruff format --check` e
  `ruff check --select F` no step de formatação, e os demais testes Python continuam fora do
  gate de formatter.
- Fact: `.github/workflows/quality-gate.yml`, step "Format C++ and Python", passou a validar
  explicitamente o contrato novo logo após `ruff check --select F tools`:
  `ruff format --check tests/host/keymap/test_shell_session_contract.py` (formatter) e
  `ruff check --select F tests/host/keymap/test_shell_session_contract.py` (mesmo linter/seletor
  já usado para `tools`, cobre sintaxe e nome indefinido), com comentário registrando que os
  testes Python legados mantêm o estilo de whitespace fora do gate.
- Fact: para o gate de formatter ser verde, o contrato foi reformatado com **ruff 0.17.1**
  (a mesma versão pinada no workflow); diff de 15 inserções/7 remoções, apenas quebras de linha
  e aspas, nenhuma asserção, fixture ou mutação alterada.
- Evidence (19:03–19:06 -03:00):

  | Comando | Exit | Resultado |
  | --- | --- | --- |
  | `make -C tests/host/keymap test_shell_session` | 0 | `shell session: 375 checks, 0 failures` |
  | `make -C tests/host/keymap test_shell_session_contract` | 0 | `PASS: shell session structural contract (10 mutations rejected)` |
  | `make -C tests/host/keymap test_image_viewer_contract` | 0 | `test_image_viewer_contract: 0 failures` |
  | `make -C tests/host/keymap test_editor_runtime_contract` | 0 | `PASS: editor runtime contract` |
  | `make -C tests/host/keymap help_unification_contract` | 0 | `PASS: unified help structural contract` |
  | `ruff format --check tests/host/keymap/test_shell_session_contract.py` (ruff 0.17.1) | 0 | `1 file already formatted` |
  | `ruff check --select F tests/host/keymap/test_shell_session_contract.py` | 0 | `All checks passed!` |
  | `python3 -m py_compile tests/host/keymap/test_shell_session_contract.py` | 0 | sem saída |
  | `git diff --check` | 0 | limpo |

  Os três contratos extras são os que leem `code-map.md` e cobrem esta área
  (`test_image_viewer_contract.py`, `test_editor_runtime_contract.py`, `help_unification_contract.py`);
  não há contrato que valide o inventário de steps do workflow.
- Decisions/assumptions: formatter = `ruff format --check` e linter = `ruff check --select F`,
  ambos com o ruff 0.17.1 instalado pelo próprio workflow via pipx (local: binário de
  `/tmp/opencode/gcovr-venv`, mesma versão). Não adicionei `cyberdeck_shell_session.cpp` /
  `test_shell_session.cpp` ao clang-format do workflow: o despacho limitou a correção ao contrato
  Python; fica como observação não bloqueante para o `reviewer`/`developer` decidir se a TU da
  sessão deve entrar numa faixa do gate de C++.
- Pending: suíte agregada/cobertura/scope guard, build ESP-IDF, CI conclusiva e validação física
  não foram reexecutados nesta rodada (sem flash). A CI run 42909818185 aponta para
  `dcf0877`, ou seja, não cobre este diff; o `reviewer` precisa dos gates amplos sobre o novo
  snapshot.
- Supersedes or discards: substitui a descrição de `code-map.md:2615` e a contagem `370` da matriz
  registradas herdadas das entradas de 18:35–18:50; fecha os dois findings do preflight do
  `reviewer` (rastreabilidade e cobertura do contrato novo no Quality Gate).
