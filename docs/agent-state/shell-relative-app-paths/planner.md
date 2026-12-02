# planner - shell-relative-app-paths

- Role: planner
- Updated: 2026-11-10 15:42 -03:00
- Code state: worktree/HEAD não aferidos (leitura apenas; sem comandos); fontes identificadas abaixo

## Dispatch objective

Planejar, sem implementar, resolução no shell de argumentos relativos de arquivo para comandos de abertura de apps; preservar caminhos absolutos e confinamento virtual.

## Work done

Plano técnico e matriz REQ/AC/TEST/NEG entregues ao developer nesta resposta; nenhuma edição de produção/testes/configuração. Pontos confirmados: `session::execute_line` entrega a linha original ao supervisor depois do shell local; o runtime divide por espaços/tabs mas envia o tail original ao app; `image <path>` exige caminho absoluto; `edit <path>` usa storage com cwd interno `/data`; `music queue <directory>` é diretório, não arquivo. Não há suporte a aspas/escape no tokenizador atual.

## Evidence

- Leituras (sem execução de comandos): `code-map.md`; `components/cyberdeck/src/apps/shell/cyberdeck_shell_session.cpp:441-633`; `components/cyberdeck/src/apps/runtime/cyberdeck_app_runtime.cpp:61-78,626-775`; `components/cyberdeck/src/apps/image/cyberdeck_image_app.cpp:205-229`; `components/cyberdeck/src/apps/editor/cyberdeck_editor_app.cpp:78-168`; `components/cyberdeck/src/apps/runtime/cyberdeck_app_storage.cpp:25-67`; `components/cyberdeck/src/apps/music/cyberdeck_music_app.cpp:594-617`; `components/cyberdeck/include/apps/shell/cyberdeck_shell_completion.h:26-76`; leitura disponível dos três documentos canônicos do toolkit.
- Comandos/testes/build/flash: não executados (despacho de descoberta read-only); exit/head: não aferidos. Timestamp aferido por leitura de `/proc/driver/rtc` (2026-11-10 18:42 UTC) e `/etc/timezone` (America/Fortaleza, UTC-03).

## Decisions and assumptions

- Preferência do usuário: resolver apenas em `cyberdeck_shell_session`, antes do `runtime.execute_line`, por whitelist `image <path>` e `edit <path>`; não alterar `runtime` nem apps para reinterpretar cwd. Preservar tail literal e semântica de espaços já existente; não introduzir sintaxe de aspas. Excluir `edit save as`, `music queue`, `cat`, `app` e comandos não relacionados do recorte mínimo.
- Risco alto: caminhos entregues ao storage de leitura/escrita e fronteira do namespace; exigir matriz negativa e tester antes do coder, além de aprovação humana do plano. Não inferir aceitação de mudança em semântica de `edit` fora de `/data`.

## Pending and risks

- Plan approval pelo usuário; verificar worktree/HEAD ao iniciar implementação, preservar edições alheias. Validar compatibilidade em `/data`, alias `/sdcard`, symlinks/`..`, limites após expansão e exclusão de help/save as; hardware Tab5 e gates finais ainda pendentes. Se o usuário esperar que `edit` grave em `/imagens`, isto altera a política de armazenamento e requer reaprovação, não ajuste silencioso.

## References

- Plano: resposta deste despacho ao developer; `code-map.md` seções de shell, runtime, editor, image e matriz de testes; `tests/host/keymap/test_shell_session.cpp`, `test_shell_app.cpp`, `test_console_dispatch.cpp`, `test_image_list.cpp`, `test_editor_app.cpp` (confirmar nome exato do último antes de editar); `tests/manual/image-viewer-validation.pt-BR.md`.

## Updates

### 2026-11-10 15:42 -03:00 - checkpoint de planejamento

- Código: nenhuma alteração pelo planner; HEAD e diff não aferidos; descoberta e plano concluídos, testes/compilação/dispositivo não executados.
- Pendente: aprovação humana do plano, cenários negativos do tester antes do coder, implementação e validações por papéis competentes.
- Supersedes or discards: none.

### 2026-11-10 15:42 -03:00 - referência de teste corrigida

- `glob tests/host/keymap/*editor*` confirmou `test_editor_model.cpp`, `test_editor_runtime_contract.py` e `test_editor_save_contract.py`; não existe `test_editor_app.cpp` no snapshot acessível.
- Supersedes or discards: referência hipotética `test_editor_app.cpp` em References; usar os testes existentes acima e novo teste comportamental de despacho se necessário.

### 2026-11-10 18:17 -03:00 - reset e replanejamento de root-SD

- Despacho: reavaliar sem implementação o gap `cd /imagens; image a.jpg` após `940bee76e6b790bd2a3b7558f126f80835a3dccd`; nenhuma alteração de código/testes/configuração ou execução de comandos pelo planner. HEAD/diff não aferidos; commit informado pelo developer e medição Tab5 de `/data` são evidências herdadas, não repetidas.
- Supersedes or discards: descarta a hipótese anterior de que restringir expansão a `/data|/system` satisfaz todo cwd do shell. `cyberdeck_vfs_namespace::resolve` rejeita primeiro componente não catalogado; o shell aceita `cd` para diretório físico virtual `/imagens`, e o visualizador aceita `/imagens/a.jpg` pela raiz SD virtual (`cyberdeck_local_shell_opendir/open_readonly` com host `/sdcard`, cwd `/`). Não é necessário abrir namespace novo no VFS nem mudar app para cumprir o exemplo.
- Decisão proposta: ampliar somente o rewrite de `image` na sessão supervisora com união lexical bounded `cwd` virtual validado + operando relativo simples, para qualquer pasta SD virtual real, inclusive `/imagens`; preservar `edit` apenas no cwd `/data` e todo o restante como antes. Validar alias `/sdcard` antes/depois da composição, não criar `realpath` na task UI; manter verificação real/no-follow no backend de imagem e teste independente de symlink. Não generalizar automaticamente a outros verbos: política de operando por comando para futuros apps é extensão adjacente.
- Evidência lida (fonte atual, sem comando): `cyberdeck_shell_session.cpp:65-160,540-565,685-721`; `cyberdeck_vfs_namespace.cpp:88-119`; `cyberdeck_local_shell.cpp:323-359,476-653,895-1016`; `cyberdeck_image_list.cpp:17-44,86-120,141-180`; `cyberdeck_image_app.cpp:206-230`; `cyberdeck_app_storage.cpp:25-88`; `test_shell_session.cpp:620-924`. RTC `/proc/driver/rtc` 2026-11-10 21:17 UTC, timezone America/Fortaleza (-03). Testes/build/flash não executados.
- Risco alto (fronteira SD, symlinks e regressão de política): tester deve completar matriz negativa antes de coder; reaprovação humana do plano que amplia `image` a diretórios root-SD fora de `/data|/system` é necessária, mesmo com objetivo relativo já aprovado. Gaps: FATFS não oferece garantia POSIX de no-follow atômico para troca concorrente de caminho; validação física do cenário `/imagens` e aceite humano ainda pendentes. Código: nenhum arquivo alterado pelo planner; estado HEAD/diff não aferido. Plano detalhado e associação REQ/TEST seguem no retorno deste despacho; próximo passo é developer obter reaprovação e despachar tester.
