# tester - shell-relative-app-paths

- Role: tester
- Updated: 2026-11-10 18:24 -03:00
- Code state: `HEAD 940bee76e6b790bd2a3b7558f126f80835a3dccd` (branch `develop`); diff de
  trabalho vazio (`sha256 e3b0c442…`, worktree limpo exceto
  `?? docs/agent-state/shell-relative-app-paths/`). Fase atual: **especificação v2
  pré-implementação** (matriz root-SD, entrada de 18:24). Entradas anteriores descrevem a
  especificação v1 e a validação do commit `5a4c4e6`; ver `## Updates` para hashes, comandos
  e resultados. Nenhuma alteração de produção/teste por mim.

## Dispatch objective

Definir, antes do `coder`, os cenários de aceite, limite, falha e regressão para resolver no
shell caminhos relativos de **operando de arquivo** de comandos de app, relativamente ao cwd
virtual do shell, preservando caminhos absolutos e sem ensinar cada app a reinterpretar cwd.
Escopo operacional: `image <path>` e `edit <path>` (este somente com cwd compatível com a
política `/data`). Fora de escopo: `music queue <dir>` (diretório), `edit save as`, aliases,
aspas/escapes, `cat`/comandos locais e `app ...`.

Critério de saída: matriz `campo/limite -> NEG-ID -> entrada/setup -> resultado esperado`
completa e suficiente para liberar o `coder`, ou blocker concreto com evidência.

## Work done

### 1. Escopo de comandos de app com operando de arquivo (verificado, não herdado)

Varredura das implementações `application::execute` e dos manifestos dos 18 apps registrados
(`cyberdeck_system_apps.cpp:361-370`) confirma **apenas dois** operandos de arquivo:

| App | Comando | Operando | Fonte |
| --- | --- | --- | --- |
| `cyberdeck.image_viewer` | `image <path>` | arquivo (imagem) | `cyberdeck_image_app.cpp:205-229` |
| `cyberdeck.editor` | `edit <path>` | arquivo (documento) | `cyberdeck_editor_app.cpp:78-169` |

`music queue <directory>` é diretório (`cyberdeck_music_app.cpp:596-603`) e fica **fora**. Os
demais (`wifi`, `ssh`, `bluetooth`, `battery`, `screen`, `log`, `netdiag`, `ota`, `demo`,
`screenshot`, `control`) não recebem arquivo. `cat` é comando local do shell e fica **fora**.

### 2. Valores reais dos limites (confirmados na fonte; nada inventado)

| Limite | Valor | Fonte |
| --- | --- | --- |
| Linha entregue ao runtime | 256 bytes (`> 256` falha) | `cyberdeck_app_runtime.cpp:12` |
| Tokens por linha | 8 (`count == 8` na 9ª palavra → falha) | `cyberdeck_app_runtime.cpp:13,74-76` |
| Path `image` | 256 bytes | `cyberdeck_image_list.h:24` |
| Nome de entrada `image` | 128 bytes | `cyberdeck_image_formats.h:20` |
| Arquivo `image` | 5 MiB | `cyberdeck_image_formats.h:16` |
| Path `edit` | 256 bytes | `cyberdeck_editor_app.cpp:98,151` |
| Documento `edit` | 12000 bytes | `cyberdeck_editor_model.h:12` |
| VFS path | 256 bytes | `cyberdeck_vfs_namespace.h:11` |
| VFS componentes | 16 | `cyberdeck_vfs_namespace.cpp:15` |
| VFS bytes por componente | 64 (`>` 64 falha) | `cyberdeck_vfs_namespace.cpp:16,21-22` |
| Linha digitada (editor de linha) | 12288 bytes | `cyberdeck_edit_line.h:99` |
| Linha do shell local | 1024 bytes | `cyberdeck_local_shell.cpp:26` |

Modelo de namespace (fonte de verdade, não `/` plano): `resolve()` normaliza `cwd`+`operand`,
aplica `.`/`..` com clamp na raiz (perdendo o histórico de traversal) e exige que o primeiro
componente seja um dos 5 namespaces `apps|data|dev|tmp|system`; `backend_for()` só considera
filesystem `data` e `system` (`data` mutável). `/sdcard` **não** é namespace.

### 3. Conclusões de limite que orientam o desenho (derivadas, com consequência de teste)

- **O limite determinante é a linha do runtime (256).** Hoje, linha > 256 faz
  `split_words` falhar → `runtime::execute_line` devolve `{}` (nem `handled` nem `rejected`)
  → a sessão cai no parser legado e imprime `unknown command; type help`
  (`cyberdeck_shell_session.cpp:630`). **Resposta explícita à pergunta do despacho: sim, a
  execução falha — e de forma confusa — se a expansão ultrapassar os limites.** Logo, é
  requisito não expandir acima do orçamento (ver `REQ-REL-05` / `NEG-REL-20..22`).
- **Nenhuma reescrita pode entregar path > 256 ao app:** `resolve()` falha antes
  (`append_component` checa `length + component_length + 1 > k_max_path_bytes`) e a falha
  deve significar pass-through. `k_max_path_bytes` de `image`/`edit` (256) deixa de ser
  binding para o caminho relativo.
- **Nome de 128 bytes é inalcançável por resolução relativa:** o componente do VFS é limitado
  a 64 bytes; 65..128 falha em `resolve()` → pass-through. Só o caminho absoluto digitado
  (intocado) chega a nomes > 64.
- **Namespaces `apps`/`tmp`/`dev` são metadata, sem backend físico:** reescrever para eles
  faria o app abrir `/sdcard/tmp/...` ou `/sdcard/apps/...`, isto é, um alvo que o shell nunca
  expõe. Por isso a reescrita exige backend filesystem (`REQ-REL-03`, `NEG-REL-12..14`).
- **CWD é a variável que quebra o editor:** o editor resolve o operando em `/data` fixo
  (`cyberdeck_app_storage.cpp:39,66-88`). De cwd `/data/fotos`, `edit a.txt` abre
  `/data/a.txt`; reescrever para `/data/fotos/a.txt` mudaria a política de armazenamento
  silenciosamente. Daí a regra estrita: `edit` só com cwd exatamente `/data`.

### 4. Decisão sobre onde/cómo reescrever (`session::execute_line`)

`execute_line` já captura `command_cwd` antes do Enter (`:460-462`), emite `entered.echo`
(`:551`), registra `log_event('I',"shell",line)` (`:552`) e `history_.add(line)` (`:553`)
**antes** do despacho (`:588` cat, `:594` shell local, `:611-621` supervisor/runtime).
Decisão especificada:

- `DEC-REL-01`: a reescrita acontece em `session::execute_line`, **depois** de echo, log e
  history, e **antes** de `dispatcher.resolve`/`runtime.execute_line`.
- `DEC-REL-02`: a `line` original continua sendo a única usada para echo, `log_event`,
  `history_.add`, `is_help_request`, `parse_detail_help_request`, `is_cat_request`,
  `local_shell().execute`, `poweroff` e para o parser legado. A expansão produz uma
  **variável separada** (`dispatched`) usada **exclusivamente** em
  `runtime.execute_line(dispatched)`.
- `DEC-REL-03`: `dispatcher.resolve` continua rodando sobre a linha original (o primeiro token
  é idêntico), então o roteamento não muda.
- `DEC-REL-04`: a reescrita só ocorre quando `dispatcher.resolve(...) == supervisor` e o
  primeiro token pertence à whitelist explícita de operandos de arquivo.
- `DEC-REL-05`: whitelist explícita e documentada — `image` sempre; `edit` somente com
  `cwd == "/data"`; `music`, `cat`, `app`, `help`, `poweroff` ausentes.
- `DEC-REL-06`: operando é a **única** palavra após o verbo (descartando separadores iniciais);
  com 2+ palavras não há reescrita.
- `DEC-REL-07`: falha de resolução (namespace inválido, metadata, `/sdcard`, `.`/`..`,
  componente > 64, > 16 componentes, path > 256, disposição acima do orçamento de linha) é
  **pass-through**: a linha vai como digitada e vale a rejeição atual. Nenhuma mensagem nova é
  introduzida.
- `DEC-REL-08`: a resolução é **lexical** (sem `stat`/`readlink`): nunca segue symlink nem
  consulta existência. O confinamento continua a cargo do VFS (`O_NOFOLLOW`/openat) e dos
  validadores dos apps.
- `DEC-REL-09`: a resolução usa o seam compartilhado existente
  `cyberdeck_vfs_namespace::resolve` (não um resolvedor novo) e exige
  `kind == namespace_path && is_filesystem_backend`.

### 5. Matriz `campo/limite -> NEG-ID -> entrada/setup -> resultado esperado`

Camadas de teste (ambas host, nenhuma de produção):
- **S (primária)** — `test_shell_session` com `cyberdeck_local_shell` real sobre raiz
  temporária (`fake_host` já faz isso: `test_shell_session.cpp:163`) + `cyberdeck_apps::runtime`
  real + app-sonda registrada capturando `args` (precedente `help_manifest_app`, `:47-56`).
  Asserções sobre o operando **trim** recebido pelo app e sobre ausência de chamada.
- **R (mensagem/política)** — app real (`image`/`editor` já entram em alvos host:
  `Makefile:298,684,697`) para mensagens exatas e para a política `/data`.

Setup comum: criar `<tmp root>/data/...` e `<tmp root>/system/...` antes de `cd`.

#### Campo: verbo / primeiro token

| NEG-ID | Entrada/setup | Resultado esperado |
| --- | --- | --- |
| NEG-REL-01 | cwd `/data`; `Image a.bmp` | sem reescrita; app-sonda **não** chamada; `unknown command; type help` |
| NEG-REL-02 | cwd `/data`; `app image a.bmp` | sem reescrita; `usage: app [list|info|start|stop] [id]` |
| NEG-REL-03 | cwd `/data`; `image2 a.bmp` | sem reescrita; `unknown command; type help` |
| NEG-REL-04 | runtime **sem** app `image` registrada; cwd `/data`; `image a.bmp` | linha não alterada; `unknown command; type help` (prova que só comando declarado no supervisor é reescrito) |

#### Campo: separadores e ausência de aspas/escape

| NEG-ID | Entrada/setup | Resultado esperado |
| --- | --- | --- |
| POS-REL-01 | cwd `/data`; `image<TAB>a.bmp` | sonda recebe (trim) `/data/a.bmp` |
| POS-REL-02 | cwd `/data`; `image   a.bmp` | sonda recebe (trim) `/data/a.bmp` |
| NEG-REL-05 | cwd `/data`; `image "a.bmp"` | aspas **não** são sintaxe (operando preserva os bytes); resultado final `image: invalid path` (R), nenhum arquivo aberto |
| NEG-REL-06 | cwd `/data`; `image a\ b.bmp` | sem escape: 2 palavras → sem reescrita; `image: invalid path` |

#### Campo: forma do caminho (relativo / absoluto / traversal / namespace)

| NEG-ID | Entrada/setup | Resultado esperado |
| --- | --- | --- |
| POS-REL-03 | cwd `/data/fotos`; `image a.bmp` | sonda recebe `/data/fotos/a.bmp`; visualizador abre o arquivo |
| POS-REL-04 | cwd `/data/fotos`; `image sub/a.bmp` | sonda recebe `/data/fotos/sub/a.bmp` |
| POS-REL-05 | cwd `/system/assets`; `image logo.png` | sonda recebe `/system/assets/logo.png` (namespace filesystem, leitura) |
| NEG-REL-07 | cwd `/data/fotos`; `image /data/b.bmp` | operando exatamente `/data/b.bmp` (sem rebase, sem prefixo duplicado) |
| NEG-REL-08 | cwd `/data`; `image /sdcard/a.bmp` | sem reescrita; `image: invalid path` (rejeição existente preservada) |
| NEG-REL-09 | cwd `/data/fotos`; `image ../a.bmp` | sem reescrita (não vira `/data/a.bmp`); `image: invalid path` |
| NEG-REL-10 | cwd `/data/fotos`; `image ./a.bmp` | sem reescrita; `image: invalid path` |
| NEG-REL-11 | cwd `/`; `image a.bmp` | sem reescrita (primeiro componente não é namespace); `image: invalid path` |
| NEG-REL-12 | cwd `/tmp`; `image a.bmp` | sem reescrita (backend metadata); `image: invalid path`; proibido virar `/sdcard/tmp/a.bmp` |
| NEG-REL-13 | cwd `/apps`; `image a.bmp` | sem reescrita; `image: invalid path` |
| NEG-REL-14 | cwd `/dev`; `image null` | sem reescrita; `image: invalid path`; proibido abrir `/dev/null` físico |
| NEG-REL-15 | cwd `/data`; `image` | `usage: image <path>`; sonda não chamada |
| NEG-REL-16 | cwd `/data`; `image   ` (só separadores) | `usage: image <path>` |
| NEG-REL-17 | cwd `/data`; `image a.bmp b.bmp` | 2 palavras → sem reescrita; `image: invalid path` |
| NEG-REL-18 | cwd `/data`; `image link.bmp` com `link.bmp` symlink para `/system/x.bmp` | resolução lexical não segue o link; app falha fechado; nenhuma leitura do alvo (asserção: mensagem = baseline + alvo não aberto) |
| NEG-REL-19 | cwd `/data/link` (link→`/system/assets`); `image logo.png` | reescrita apenas lexical (`/data/link/logo.png`); abertura falha fechada; proibido ler `/system/assets/logo.png` |

#### Campo: orçamento de linha do runtime (256) — limite determinante

| NEG-ID | Entrada/setup | Resultado esperado |
| --- | --- | --- |
| POS-REL-06 | cwd `/data`; linha digitada cujo resultado expandido tem **exatamente 256** bytes | reescreve; sonda recebe o path; runtime handle (sem `unknown command`) |
| NEG-REL-20 | cwd `/data`; linha digitada ≤256 cuja expansão daria **257** | sem reescrita; `image: invalid path`; **explicitamente não** `unknown command; type help` |
| NEG-REL-21 | linha digitada >256 (ex. 260) | baseline preservado: `unknown command; type help` (não melhorar nesta entrega) |
| NEG-REL-22 | `image a b c d e f g h` (9 tokens) | sem reescrita; `unknown command; type help` (limite 8 preservado) |

#### Campo: VFS (256 / 16 componentes / 64 bytes por componente)

| NEG-ID | Entrada/setup | Resultado esperado |
| --- | --- | --- |
| POS-REL-07 | cwd `/data`; componente de **exatamente 64** bytes | reescreve (limite inclusivo) |
| NEG-REL-23 | cwd `/data`; componente de **65** bytes | `resolve()` falha → pass-through; `image: invalid path`; e `image /data/<65B>/a.bmp` absoluto continua como baseline (proibido truncar componente) |
| POS-REL-08 | cwd `/data`; path resolvido com **exatamente 16** componentes | reescreve |
| NEG-REL-24 | cwd `/data`; path resolvido com **17** componentes | pass-through; `image: invalid path` |
| NEG-REL-25 | cwd profundo cujo `|cwd|+1+|operando| = 257` | `resolve()` falha → pass-through; `image: invalid path` |

#### Campo: `edit` e política `/data` (+ subcomandos reservados)

| NEG-ID | Entrada/setup | Resultado esperado |
| --- | --- | --- |
| POS-REL-09 | cwd `/data`; `edit a.txt` | sonda recebe `/data/a.txt`; app real abre o **mesmo** arquivo que hoje (`/sdcard/data/a.txt`) |
| NEG-REL-26 | cwd `/data/fotos`; `edit a.txt` | **sem** reescrita; continua abrindo `/data/a.txt` (não `/data/fotos/a.txt`) |
| NEG-REL-27 | cwd `/`; `edit a.txt` | sem reescrita; continua abrindo `/data/a.txt` |
| NEG-REL-28 | cwd `/data`; `edit save` | não reescreve (subcomando reservado); `edit: saved` ou `edit: no file` conforme estado; **nunca** `edit /data/save` |
| NEG-REL-29 | cwd `/data`; `edit save as x.txt` | não reescreve (fora de escopo); `edit: confirm save as` |
| NEG-REL-30 | cwd `/data`; `edit /data/a.txt` | operando inalterado |
| NEG-REL-31 | cwd `/data`; `edit ../a.txt` | sem reescrita; `edit: read failed` (cat rejeita `..`) |
| NEG-REL-32 | cwd `/data`; `edit` | `edit: path required` |
| NEG-REL-33 | cwd `/data`; `edit save as confirm` | não reescreve; comportamento de confirmação inalterado |

#### Campo: preservação de contexto da sessão e não-regressão de rotas

| NEG-ID | Entrada/setup | Resultado esperado |
| --- | --- | --- |
| NEG-REL-34 | cwd `/data`; `image a.bmp` | echo exatamente `/$ image a.bmp` (linha digitada, não a expandida) |
| NEG-REL-35 | após NEG-REL-34, tecla ↑ | linha recuperada é `image a.bmp` |
| NEG-REL-36 | após NEG-REL-34, `recent_events` | registro contém `image a.bmp` (linha digitada) |
| NEG-REL-37 | SSH `CONNECTED`; `image a.bmp` | `ssh_send_data` recebe `image a.bmp\n` **verbatim**; nenhuma expansão |
| NEG-REL-38 | `help image` | bloco de ajuda do app inalterado na forma; se o texto citar caminho absoluto, deve refletir o novo suporte (REQ-REL-06) |
| NEG-REL-39 | `poweroff`, `poweroff -h` | inalterados |
| NEG-REL-40 | cwd `/data`; `cat a.txt` | inalterado (comando local, sem reescrita) |
| NEG-REL-41 | cwd `/data`; `music queue musica` | **sem** reescrita (diretório fora de escopo); mensagem baseline do scan |
| POS-REL-10 | cwd `/data`; `image a.bmp` duas vezes | mesmo resultado nas duas; sem estado residual |

### 6. Requisitos positivos e compatibilidade (rastreáveis)

- `REQ-REL-01` / `AC-REL-01`: `image <rel>` resolve contra o cwd virtual e abre o arquivo
  (POS-REL-03/04, POS-REL-10).
- `REQ-REL-02` / `AC-REL-02`: caminho absoluto é entregue byte a byte como digitado
  (NEG-REL-07, NEG-REL-30).
- `REQ-REL-03` / `AC-REL-03`: só backend filesystem (`data`, `system`) é alvo de reescrita;
  metadata/`dev`/`sdcard`/namespace inválido ficam pass-through (NEG-REL-08, 11-14).
- `REQ-REL-04` / `AC-REL-04`: `edit` só reescreve com cwd exatamente `/data`; em qualquer outro
  cwd a política `/data` do editor permanece (POS-REL-09, NEG-REL-26/27).
- `REQ-REL-05` / `AC-REL-05`: nenhuma expansão pode empurrar a linha acima de 256 bytes nem
  degradar para `unknown command` (POS-REL-06, NEG-REL-20/21/22).
- `REQ-REL-06` / `AC-REL-06`: texto de ajuda/manifesto, `README.md`, `README.pt-BR.md`,
  `docs/ARCHITECTURE*.md`, `code-map.md` e `tests/manual/*` deixam de afirmar que só caminho
  absoluto é aceito, derivando a constante da fonte (NEG-REL-38 + contrato de help existente).
- `REQ-REL-07` / `AC-REL-07`: echo, log e history preservam a linha digitada; SSH e comandos
  locais não são afetados (NEG-REL-34..37, 39, 40).
- `REQ-REL-08` / `AC-REL-08`: `.`/`..` não são expandidos (pass-through), mantendo a rejeição
  atual de traversal (NEG-REL-09/10, NEG-REL-31).
- `REQ-REL-09` / `AC-REL-09`: `cat`, `music queue`, `app ...`, aliases e `edit save as` não são
  reescritos (NEG-REL-02, 17, 29, 33, 40, 41).

### 7. Ambiguidades e premissas (declaradas, não bloqueantes)

- `A-REL-01`: `.`/`..` **não** expandidos. Expandi-los (clamp do VFS) daria a `image ../a.bmp`
  um efeito que `cat`/`ls` não têm, ampliando a semântica além do pedido. Premissa: o pedido
  "caminho relativo" é atendido por `nome` e `sub/nome`. Se o usuário quiser `..`, é mudança de
  comportamento e exige reaprovação.
- `A-REL-02`: `edit` restrito a cwd exatamente `/data` (subdiretório muda o alvo físico).
- `A-REL-03`: `A-REL-01`/`A-REL-02` mantêm o comportamento atual em todos os casos de falha,
  por isso não bloqueiam o `coder`; qualquer relaxamento precisa voltar ao `developer`.
- `A-REL-04`: espaços à direita podem ser normalizados; as asserções usam o operando **trim**,
  nunca comparação byte-a-byte do tail com espaços finais.
- `A-REL-05`: a whitelist é uma tabela explícita com teste estrutural que exige `image` e
  `edit` declarados por manifestos e proíbe `music`, `cat`, `app` (evita drift silencioso
  quando um app futuro ganhar operando de arquivo).

**Blockers:** nenhum. `cenarios_prontos: sim` para despachar o `coder`, condicionado a
`A-REL-01`/`A-REL-02` serem aceitos como defaults (preservam o comportamento atual). Se o
usuário esperar `..` expandido ou `edit` de subdiretório gravar em `/data/sub/...`, o
comportamento e a política de armazenamento mudam → volta ao `developer`/usuário antes do
`coder`.

### 8. O que o tester fará depois da implementação

Adicionar em `test_shell_session.cpp` (camada S: sonda capturando `args`, cwd dirigido por
`cd` com diretórios reais na raiz temporária) e, para mensagens/política, casos focados nos
alvos existentes de `image`/`editor`; rodar apenas esses alvos (`make -C tests/host/keymap
test_shell_session`, `test_image_*`, `test_editor_*`) e regressões direcionadas
(`test_shell_help`, `test_console_dispatch`). Suíte ampla/cobertura ficam com o `reviewer`.

## Evidence

- Estado: `date '+%Y-%m-%d %H:%M %z'` → `2026-11-10 16:52 -0300`; `git rev-parse HEAD` →
  `5a4c4e69661478056f572b7990a2f8d9bfbb96fa`; `git diff | sha256sum` → hash do diff vazio;
  `git status --porcelain` → apenas `?? docs/agent-state/shell-relative-app-paths/`.
- Leituras (sem execução de testes, fase de especificação): `code-map.md`;
  `cyberdeck_shell_session.cpp:441-633`; `cyberdeck_app_runtime.cpp:12-13,61-79,626-775`;
  `cyberdeck_image_app.cpp:35-59,205-229`; `cyberdeck_image_list.h:23-24`;
  `cyberdeck_image_list.cpp:86-120`; `cyberdeck_image_formats.h:16,20`;
  `cyberdeck_editor_app.cpp:78-169`; `cyberdeck_editor_model.h:12`;
  `cyberdeck_app_storage.cpp:25-92`; `cyberdeck_vfs_namespace.{h,cpp}`;
  `cyberdeck_local_shell.{h,cpp}:104-155,200-362,470-606,882-1059`;
  `cyberdeck_music_app.cpp:594-603`; `cyberdeck_shell_console.cpp:124-168`;
  `cyberdeck_shell_completion.h`; `cyberdeck_edit_line.h:99`;
  `tests/host/keymap/Makefile:192,298,684,697`; `tests/host/keymap/test_shell_session.cpp:47-56,163,376-381`.
- Testes/build/flash: **não executados** nesta etapa (nenhum código ou teste foi alterado;
  não há o que executar ainda). Nenhuma ação de recuperação em ambiente físico.

## Decisions and assumptions

- `DEC-REL-01..09` (seção 4): ponto de reescrita, separação `line`/`dispatched`, resolve sobre
  a linha original, whitelist condicionada a `supervisor`, pass-through em falha, resolução
  lexical via `cyberdeck_vfs_namespace::resolve` com backend filesystem.
- `A-REL-01..05` (seção 7): `..`/`.` pass-through; `edit` só em `/data`; asserções por trim;
  whitelist com teste estrutural.
- Nenhum uso de Jev: as decisões foram determinadas por fonte/regra do projeto, não por
  julgamento semântico ambíguo.

## Pending and risks

- Implementação e testes (nenhum escrito ainda, por desenho).
- `risks`:
  1. **Texto de ajuda/manifesto stale** — `image` declara "path: absolute ... SD namespace" em
     `cyberdeck_image_app.cpp:56-57`; se não for atualizado, o help publicado mente sobre o
     comportamento aceito (por isso `REQ-REL-06`).
  2. **Drift da whitelist** — um app futuro com operando de arquivo não será resolvido; o teste
     estrutural de `A-REL-05` reduz, mas não elimina o risco de decisão nova não registrada.
  3. **Tab completion** não completa `image`/`edit` (`kPathCommands` só tem comandos locais);
     lacuna adjacente, fora do escopo aprovado, registrada como débito.
  4. **Editor**: qualquer tentação de "generalizar" a resolução para subdiretórios muda a
     política de armazenamento (escrita em `/data/sub/...`); `NEG-REL-26` deve falhar se isso
     acontecer.
  5. **Mensagens em falha de resolução** precisam continuar idênticas ao baseline; se o coder
     introduzir mensagem nova, `NEG-REL-15..19, 23..31` quebram (intencional).
  6. Validação física no Tab5 (cwd real, SD/FATFS sem symlink) permanece pendente após
     implementação; os cenários acima são host e não provam FATFS nem teclado real.
- Nenhum blocker para iniciar o `coder` (ver seção 7).

## References

- Despacho do `developer` desta tarefa; nota do `planner` em
  `docs/agent-state/shell-relative-app-paths/planner.md`.
- Fontes citadas na seção Evidence (caminhos e faixas de linha).
- Padrões de teste reaproveitáveis: `tests/host/keymap/test_shell_session.cpp`,
  `test_shell_help.cpp`, `test_image_list.cpp`, `test_editor_model.cpp`,
  `tests/manual/image-viewer-validation.pt-BR.md`, `tests/host/keymap/editor_traceability.md`.
- Documentos canônicos: `agent-toolkit/workflows/developer-workflow.md`,
  `agent-toolkit/templates/task-note.md`.

## Updates

### 2026-11-10 16:52 -03:00 - matriz negativa completa; cenarios_prontos

- Fact: matriz `campo/limite -> NEG-ID -> entrada/setup -> resultado esperado` fechada com 41
  `NEG-REL-*` e 10 `POS-REL-*`, limites derivados da fonte (runtime 256/8; VFS 256/16/64;
  image 256/128/5 MiB; editor 256/12000 + cwd `/data`). Confirmação pedida: expansão acima de
  256 degrada hoje para `unknown command; type help` (`cyberdeck_shell_session.cpp:630`), logo
  não expandir acima do orçamento é requisito (`REQ-REL-05`).
- Fact: escopo de operando de arquivo confirmado em fonte como **somente** `image` e `edit`;
  `music queue` excluído por ser diretório.
- Supersedes or discards: substitui integralmente o retorno anterior desta sessão que só
  descrevia o conteúdo da matriz sem gravá-la (execução interrompida por limite de passos).
  Fecha a premissa `cenarios_prontos: sim`, condicionada a `A-REL-01`/`A-REL-02`.

### 2026-11-10 17:07 -03:00 - validação independente pós-coder: camada S auditada, 4 mutações, 1 defeito de doc

- Code state: `HEAD 5a4c4e69661478056f572b7990a2f8d9bfbb96fa`. Diff do coder
  `f687eab7a23cfb86076a5d1b0edc3cf637b52470d8e697a54ad26c2597d692fe` (12 arquivos); estado
  atual após MINHAS edições de teste `efa68625d101fa7ebd10de40ebb4a7d9d6a367fb9ce1e6f7874486f2491da79a`.
  Único arquivo que alterei: `tests/host/keymap/test_shell_session.cpp`
  (sha256 `8ba0d9f0bbf88f5b8fcc130b8e6316d9afc29787a7e5b473f2f721f1f05af777`).
  TU de produção intocada: `cyberdeck_shell_session.cpp` sha256
  `d19b0fb179ee030d43f1b9f0a21b9eaaa7b2fcd9fa73bf8a888790408cb79655` (idêntico ao backup
  pré-mutação; confirmado por `sha256sum -c` após cada mutação).
- Fact: revisão independente do código confirma os pontos exigidos no despacho.
  (a) `dispatched` é construído em `:717-721` e usado **só** em `runtime.execute_line`
  (grep: 3 ocorrências, nenhuma outra leitura); `line` segue para echo/log/history/help/cat/
  shell local/poweroff/SSH/parser legado.
  (b) Whitelist em `allows_relative_file_operand` (`:95-99`): `image` sempre, `edit` só com
  `cwd == "/data"`; operando = palavra única após o verbo, com rejeição de segundo argumento,
  de `/` inicial e de componente vazio/`.`/`..` (`:104-142`), mais `edit save` reservado.
  (c) Resolução lexical via `cyberdeck_vfs_namespace::resolve` + `is_filesystem_backend`
  (`:144-150`), sem `stat`/`readlink`; metadata/`dev`/`sdcard`/namespace inválido ⇒ pass-through.
  (d) Orçamento `operand_start + resolved_length > 256` (`:153`) com `operand_start` real
  (prefixo preservado), não um literal de 6.
  (e) Editor em `/data` sem alteração de app; subcomandos reservados intactos.
- Fact: **a matriz inicial estava incompleta em 4 pontos** — corrigidos por mim, apenas em
  teste: `NEG-REL-09b/10b` (com cwd `/data/fotos` o clamp do resolver transformaria `..`/`.` em
  alvo válido; só o guard local impede — o caso do coder rodava em `/data`, onde o resolver já
  falha), `NEG-REL-20b` (orçamento usa o prefixo real: mesma resolução de 250 bytes despacha com
  1 separador e é pass-through com 2), `NEG-REL-05` (aspas literais), `NEG-REL-16` (operando só
  com separadores), `POS-REL-11` (`edit sub/a.txt` em `/data`). Também **endureci** `NEG-REL-19`:
  o teste do coder aceitava dois mundos (`if (cwd == "/data/linkdir") ... else ...`); agora
  assere deterministicamente `cd` recusado por symlink + cwd inalterado, com o ramo "cwd
  symlink" registrado como inalcançável pela sessão (o shell local recusa componente symlink;
  `cyberdeck_local_shell.cpp:93-101,971`).
- Fact: `NEG-REL-25` (resolved > 256 com cwd profundo) é **dominado** e não recebeu teste: o
  `resolve()` falha em 257+, mas qualquer resolved > 250 já é recusado pelo orçamento do
  runtime; a saída observável (pass-through) é idêntica, então o caso não discrimina. Registrado
  como justificativa, não como lacuna.
- Fact: camada **R** (apps reais) não recebeu teste novo: as mensagens (`usage: image <path>`,
  `image: invalid path`, `edit: path required`) e a política `/data` do editor já são fixadas por
  `test_image_list.cpp`/contratos de imagem e pelo contrato do editor, e a sessão prova o
  operando entregue; duplicar o app real traria só custo de fixture FreeRTOS sem discriminação
  nova. Limitação declarada: a integração fim-a-fim `image <rel>` em dispositivo não é coberta
  por host.
- Evidence (comandos executados, exit, horário; nenhum gate amplo):
  - `make -C tests/host/keymap test_shell_session` | exit 0 | `319 checks, 0 failures` | 17:06 -03:00 (baseline do coder era 306/0; +13 asserções minhas).
  - `make -C tests/host/keymap test_shell_help` | exit 0 | `249 checks, 0 failures`.
  - `make -C tests/host/keymap test_shell_help_contract` | exit 0 | `PASS` + `8 mutations rejected`.
  - `make -C tests/host/keymap test_console_dispatch` | exit 0 | `28 checks, 0 failures`.
  - `make -C tests/host/keymap test_shell_app` | exit 0 | `PASS: shell application (288 checks)`.
  - `make -C tests/host/keymap test_editor_runtime_contract` | exit 0 | `PASS`.
  - `make -C tests/host/keymap test_image_viewer_contract` | exit 0 | sem saída de falha.
  - `git diff --check` | exit 0.
  - Sensibilidade por mutação temporária na TU de produção (backup em `/tmp/opencode/`, restaurado e `sha256sum -c` OK após cada uma):
    `M1` `>`→`>=` no orçamento ⇒ 2 falhas (POS-REL-06, NEG-REL-20b);
    `M2` `edit` aceito em qualquer cwd ⇒ 1 falha (NEG-REL-26);
    `M3` backend filesystem removido ⇒ 3 falhas (NEG-REL-14 e vizinhos);
    `M4` guard de `..` removido ⇒ 1 falha (NEG-REL-09b);
    `M5` `edit save` liberado como path ⇒ 1 falha (NEG-REL-28).
- **DEFEITO de produção (Low, documentação/help)** — rotear ao `coder`: o texto do manifesto
  `cyberdeck.image_viewer` passou a dizer `path: .bmp/.jpg/.jpeg/.png under /data or /system`
  (`cyberdeck_image_app.cpp:55-57`), mas o caminho **absoluto** continua aceito fora desses
  namespaces: `image::valid_directory_path("/fotos")` e `split_image_path("/fotos/a.bmp")` são
  verdadeiros (`tests/host/keymap/test_image_list.cpp:198-213`), o README diz "inside the virtual
  namespace (`/fotos/a.bmp`)" e o próprio roteiro manual mantém o passo A1 `image /fotos/a.bmp`
  como válido. A restrição `/data|/system` vale só para o operando **relativo**. Correção
  sugerida: separar as duas frases (absoluto no namespace virtual; relativo resolvido do cwd,
  apenas `/data`/`/system`) e reexecutar `test_shell_help` + `test_shell_help_contract`.
- Fact (débito de documentação, mesmo responsável): a linha nova da matriz em `code-map.md`
  enumera `POS-REL-01..10 / NEG-REL-01..17,20..24,26..32,34..41` e não inclui os IDs que criei
  (`POS-REL-11`, `NEG-REL-05` já coberto pela faixa 01..17, `NEG-REL-09b/10b/20b`); atualizar a
  faixa ao corrigir o help.
- Pendente/limitações: suíte agregada, cobertura/scope guard, `idf.py build` (o
  `test_image_stack_frame_contract` do coder falhou por ELF obsoleto — artefato de build, não
  defeito de código) e validação física no Tab5 (cwd real, FATFS sem symlink, teclado real)
  seguem com `reviewer`/etapa de dispositivo; `.`/`..` continuam não expandidos (`A-REL-01`)
  e `edit` continua restrito a `/data` (`A-REL-02`).
- Supersedes or discards: encerra o item "revisão independente do tester sobre a cobertura REL
  … ainda não ocorreu" da nota do coder; corrige a afirmação implícita de que a matriz inicial
  cobria traversal em subdiretório e orçamento com prefixo variável.

### 2026-11-10 17:09 -03:00 - correção do help revalidada; defeito Low fechado

- Code state: `HEAD 5a4c4e69661478056f572b7990a2f8d9bfbb96fa`; diff atual
  `85830981f6d21f165a1a801fa6471987465b6b3c3a37b81f10d162ca04f6b268` (antes da correção do
  help era `efa68625d101fa7ebd10de40ebb4a7d9d6a367fb9ce1e6f7874486f2491da79a`).
  Hashes por arquivo: `cyberdeck_shell_session.cpp` = `d19b0fb179ee030d…` e
  `test_shell_session.cpp` = `8ba0d9f0bbf88f5b…` — **inalterados** em relação à minha entrada
  anterior; só mudaram o help do manifesto
  (`cyberdeck_image_app.cpp` = `47847e1df59dc76a3cda725d56d98ef07da9e2254c5e34c483fef5e44c3b26af`),
  o golden/fixture de help, o contrato e o `code-map.md`.
- Fact: o defeito Low que reportei está fechado. Texto atual do manifesto:
  `path: absolute .bmp/.jpg/.jpeg/.png inside the virtual namespace; a single relative operand
  resolves from the shell cwd (only /data or /system); left/right browses the same directory;
  Esc closes`. Agora separa (i) absoluto no namespace virtual — coerente com
  `valid_directory_path("/fotos")` verdadeiro (`test_image_list.cpp:198-213`), com o README
  ("inside the virtual namespace (`/fotos/a.bmp`)") e com o passo A1 do roteiro manual — de
  (ii) relativo resolvido do cwd, restrito a `/data`/`/system`, coerente com
  `allows_relative_file_operand`/`is_filesystem_backend`.
- Fact: `code-map.md` foi atualizado e agora lista `POS-REL-01..11` e
  `NEG-REL-01..17 (incl. 05/09b/10b/16), 19, 20..24 (incl. 20b), 26..32, 34..41` com
  `319 checks` — o débito de IDs que apontei está fechado.
- Fact: `test_shell_help.cpp` (fixture `image_usage_manifest` + golden `TEST-IMG-HELP-02`) e
  `test_shell_help_contract.py` (`IMAGE_USAGE`) carregam exatamente o texto novo; como o
  contrato reconcilia a fixture com o manifesto real, golden e produção não podem divergir sem
  falha.
- Assertividade (mutação temporária na TU de produção, backup em `/tmp/opencode/`, restaurado):
  trocar `inside the virtual namespace` por `inside the SD namespace` (texto antigo) ⇒
  `test_shell_help_contract` **exit ≠ 0** com `FAIL: 1 structural application-help checks`;
  restauração confirmada por sha256 `47847e1df59dc76a…` e contrato novamente exit 0. Não é
  reconciliação stale.
- Evidence (comandos executados agora, nenhum gate amplo):
  - `make -C tests/host/keymap test_shell_help` | exit 0 | `249 checks, 0 failures` | 17:09 -03:00.
  - `make -C tests/host/keymap test_shell_help_contract` | exit 0 | `PASS` (8 mutações) | 17:09 -03:00; reexecutado após a restauração da mutação, exit 0.
  - `make -C tests/host/keymap test_shell_session` | exit 0 | `319 checks, 0 failures` | 17:09 -03:00.
  - `make -C tests/host/keymap test_image_viewer_contract` | exit 0 | 17:09 -03:00.
  - `git diff --check` | exit 0.
- Fact: os testes comportamentais de resolução **não ficaram stale**: a TU de produção da
  sessão e o meu arquivo de teste têm os mesmos hashes da validação anterior, e os únicos deltas
  foram texto de help, fixture/golden/contrato e `code-map.md`. Logo `319/0` mede o mesmo código
  de comportamento já auditado.
- Nit residual (não bloqueante, não reabro ciclo): o parêntese `(only /data or /system)` pode ser
  lido como restrição do **cwd**; ele descreve o **namespace de destino** (de `/data/fotos`,
  `image a.bmp` resolve para `/data/...`, e é isso que POS-REL-03 fixa). Sem contradição com
  README/roteiro, que não impõem cwd; classifico como estilo, não defeito.
- Pendente: suíte agregada, cobertura/scope guard, `idf.py build` e validação física no Tab5
  seguem com `reviewer`/etapa de dispositivo.
- Supersedes or discards: fecha o defeito Low de help e o débito de IDs do `code-map.md`
  registrados na entrada de 17:07. Nenhum item novo em aberto do meu lado.

### 2026-11-10 17:18 -03:00 - validação no Tab5 do comportamento alvo (OTA 1.19.0)

- Code state do host: `HEAD 5a4c4e69661478056f572b7990a2f8d9bfbb96fa`; diff
  `3a87e2f818033de76ca052d0186f9275451a8114218cfe0255d1b5b2506337d5`. O delta em relação à
  minha entrada de 17:09 (`85830981…`) é **apenas** `code-map.md` (mtime 17:11:40, texto de
  documentação); as TUs de produção seguem idênticas: `cyberdeck_shell_session.cpp` =
  `d19b0fb179ee030d43f1b9f0a21b9eaaa7b2fcd9fa73bf8a888790408cb79655` e
  `cyberdeck_image_app.cpp` = `47847e1df59dc76a3cda725d56d98ef07da9e2254c5e34c483fef5e44c3b26af`;
  `test_shell_session.cpp` = `8ba0d9f0…`. Nada além de documentação mudou depois dos meus
  319/0, então o gate host não ficou stale.
- Firmware alvo conferido localmente: `build/cyberdeck5.bin` 2.805.360 B, `version.txt` 1.19.0,
  SHA-256 `b1cf29de11043b337c136e07e63a168bdf8754e5db8e4599592f1f411b068263` (ESP-IDF 6.1,
  esp32p4, informado pelo coder e reconferido aqui).
- Cadeia de atualização (OTA autenticada, autorizada neste despacho):
  - antes: `sys.info` ⇒ `fw_version 1.18.2`, `uptime 02:46:18`, `safe_mode false`,
    `interrupted_boots 0`, `recovery_persisted true`; `wifi.status` ⇒ `has_ip true`,
    `ip 192.168.68.129`; chave `~/.config/cyberdeck5/ota.key` presente (0600).
  - `python3 tools/update_firmware.py --host 192.168.68.129 --firmware build/cyberdeck5.bin --silent`
    | exit 0 | `{"state":"activating"}` + `Device booted firmware 1.19.0`.
  - depois: `sys.info` ⇒ `fw_version 1.19.0`, `uptime 00:00:15`, `safe_mode false`,
    `interrupted_boots 0`; header da UI passou a mostrar `CYBERDECK5 1.19.0`;
    `GET /ota/status` ⇒ `running_version 1.19.0`, `running_slot 4325376`, `running_valid true`.
    Nenhuma rota USB/bootloader usada, nenhum reset extra, nenhum segredo exposto.
- Fixture criada por mim (nome único) e removida ao final:
  `/data/relval-rel1110-1719/a.bmp` (8x8 24-bit, 246 B, `fs.write` crc32 2818409253) e
  `/data/relval-rel1110-1719/sub/a.txt` (16 B, conteúdo `REL-FIXTURE-1719`, crc32 228940658).
  `mkdir` dos dois diretórios via shell local; nenhum dado preexistente tocado.
- Roteiro focado no dispositivo (cwd real, evidência `ui.dump`/`term.dump`):
  - **S1 relativo** — `cd /data/relval-rel1110-1719` + `image a.bmp`: echo exatamente
    `/data/relval-rel1110-1719$ image a.bmp` (linha digitada, **não** expandida) e surface do
    visualizador com `a.bmp`, `1/1` e dica `left/right browse  Esc close`. `ui.escape` devolveu
    `/data/relval-rel1110-1719$ ` sem mensagem de erro. ⇒ `REQ-REL-01`, `NEG-REL-34` (echo) e
    `NEG-REL-35/36` (histórico/log, já provados no host) confirmados no alvo.
  - **S2 absoluto** — `image /data/relval-rel1110-1719/a.bmp` no mesmo cwd: echo literal do
    caminho absoluto e viewer `a.bmp 1/1`, sem rebase ⇒ `REQ-REL-02`, `NEG-REL-07`.
  - **S3 traversal** — `image ../relval-rel1110-1719/a.bmp` no mesmo cwd: terminal recebeu
    `image: invalid path` e `ui.dump` **sem** surface de visualizador (nenhum label
    `left/right`). Caso discriminante: o clamp do resolver daria
    `/data/relval-rel1110-1719/a.bmp`, que existe e abriria se `..` fosse expandido ⇒
    `REQ-REL-08`, `NEG-REL-09/09b` confirmados no alvo.
  - **S4a editor com reescrita** — `cd /data` + `edit relval-rel1110-1719/sub/a.txt`: editor
    abriu o fixture (`ui.dump` com `|REL-FIXTURE-1719`), `Esc` fechou limpo
    (`edit: opened` seguido de `/data$ `, sem prompt de salvar) ⇒ `POS-REL-09/11`.
  - **S4b editor fora da política** — `cd /data/relval-rel1110-1719` + `edit sub/a.txt`:
    editor abriu documento **vazio** (só `|`, sem `REL-FIXTURE-1719`), provando que o operando
    **não** foi reescrito e a política fixa `/data` continua valendo (alvo `/data/sub/a.txt`);
    `Esc` fechou sem salvar, `/data` **não** ganhou entrada `sub` e
    `cat /data/relval-rel1110-1719/sub/a.txt` devolveu `REL-FIXTURE-1719` inalterado ⇒
    `REQ-REL-04`, `NEG-REL-26`.
  - Estabilidade: `uptime` monotônico no mesmo boot durante todo o roteiro
    (00:00:15 → 00:01:04 → 00:01:43), `safe_mode false`, `interrupted_boots 0`, heap livre
    ~31,38 MB; nenhum panic/reboot observado. Limpeza: `rm -r /data/relval-rel1110-1719`,
    `ls /data` voltou à listagem preexistente (`com.tab5.notas`, `e2e-editor.txt`,
    `phase3-poweroff-canary-20261105.txt`, `poweroff-acceptance-2259ed40.txt`, `teste1..3.txt`).
- Limitações desta validação física: um único boot/fixture; sem teclado físico (usei
  `ui.type`/`ui.escape` da ponte USB, então a injeção de `Esc` cobre o caminho virtual, não a
  tecla real); FATFS não tem symlink, logo `NEG-REL-18/19` permanecem host-only; não testei
  crashes, degradação, boot sem SD nem Wi-Fi/credenciais, conforme o despacho.
- Aceite manual deste recorte: **medido** para S1–S4b. A aceitação final do comportamento
  físico pelo usuário segue como etapa humana; `reviewer` mantém os gates amplos
  (suíte agregada, cobertura/scope guard) já reportados verdes pelo coder.
- Supersedes or discards: não substitui nada; complementa a validação host com evidência no
  dispositivo. `NEG-REL-25` continua dominado e `A-REL-01/02` seguem como premissas aceitas.




### 2026-11-10 18:24 -03:00 - reset pós-reaprovação: matriz v2 do novo algoritmo root-SD (`/imagens`)

- **Reset de sessão e hipótese superseded.** Esta entrada abre análise limpa, após o plano ter
  sido reprovado parcialmente pelo gap `cd /imagens; image a.jpg` e reaprovado pelo usuário com
  escopo corrigido. **Descarta** a hipótese da v1 de que restringir a expansão aos backends
  `/data|/system` satisfazia todo cwd do shell e, com ela: `REQ-REL-03` (v1), `NEG-REL-11` (v1:
  cwd `/` sem reescrita), o `A-REL-03` na parte "preserva o comportamento atual em todos os
  casos", e as referências de 17:07/17:09 a "cwd fora de namespace não é reescrito". Permanecem
  válidos: `A-REL-01` (`.`/`..` pass-through), `A-REL-02` (`edit` só em `/data`), e todo o
  restante da matriz v1 não citado aqui. A ferramenta MCP `note_tester_append` não está
  disponível neste harness → append manual, conforme fallback do template.
- Snapshot aferido: `date` → `2026-11-10 18:24 -0300`; `git rev-parse HEAD` →
  `940bee76e6b790bd2a3b7558f126f80835a3dccd`; `git diff | sha256sum` →
  `e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855` (diff vazio);
  `git status --porcelain` → apenas `?? docs/agent-state/shell-relative-app-paths/`.
  Hashes das fontes lidas: `cyberdeck_shell_session.cpp` `d19b0fb1…cb79655`,
  `cyberdeck_vfs_namespace.cpp` `bd1121a7…` , `cyberdeck_local_shell.cpp` `a88c38a2…`,
  `cyberdeck_app_runtime.cpp` `8ada2257…`, `cyberdeck_image_app.cpp` `47847e1d…`,
  `test_shell_session.cpp` `8ba0d9f0…` (mesmos hashes da v1 para sessão/teste → a matriz v1
  media o mesmo código de produção, agora parcialmente obsoleto por escopo, não por drift).
- **Gap medido com código de produção** (não só por leitura): binário descartável em
  `/tmp/opencode/relprobe` compilado com `cyberdeck_vfs_namespace.cpp` real e chamando
  `cyberdeck_vfs_namespace::resolve`/`is_filesystem_backend` → `cwd=/imagens operand=a.jpg
  resolve=0`; `cwd=/ operand=a.jpg resolve=0`; `cwd=/imagens operand=sub/a.jpg resolve=0`;
  `cwd=/data/fotos operand=a.bmp resolve=1 /data/fotos/a.bmp fs=1`;
  `cwd=/system/assets operand=a.bmp resolve=1 fs=1`; `cwd=/imagens/dev operand=a.jpg
  resolve=0`; `cwd=/tmp operand=a.bmp resolve=1 /tmp/a.bmp fs=0`. Consequência: em
  `940bee7`, `expand_app_file_operand` devolve `false` para `/imagens` e `/` → a linha vai
  literal → o app recebe `a.jpg` → `split_image_path` exige `/` inicial
  (`cyberdeck_image_list.cpp:110`) → **`image: invalid path`**. Exatamente o defeito
  reportado pelo usuário.

#### 1. Limites e valores confirmados na fonte (nada fixado de memória)

| Limite | Valor | Fonte |
| --- | --- | --- |
| Linha entregue ao runtime | 256 (`> 256` ⇒ `{}` ⇒ `unknown command`) | `cyberdeck_app_runtime.cpp:12,62-64,626-633` |
| Tokens por linha | 8 (9ª palavra ⇒ `{}`) | `cyberdeck_app_runtime.cpp:13,74-76` |
| Orçamento da sessão | `operand_start + resolved > 256` ⇒ pass-through | `cyberdeck_shell_session.cpp:84,153` |
| Path `image` | 256 | `cyberdeck_image_list.h:24`; `image_list.cpp:87,110` |
| Nome `image` | 5..128 (abaixo de 5 = sem extensão válida) | `cyberdeck_image_formats.h:20,27-30`; `image_list.cpp:116` |
| Arquivo `image` | 5 MiB | `cyberdeck_image_formats.h:16` |
| Backend leitura/dir | input ≤ 256; componente ≤ 255; sem `\`, `.`, `..` | `cyberdeck_local_shell.cpp:479,524,133-155` |
| VFS namespace (ramo `/data|/system`) | 256 path, 16 componentes, 64 B/componente | `cyberdeck_vfs_namespace.cpp:15-16,18-29` |
| `edit` | path 256; documento 12000; cwd interno fixo `/data` | `cyberdeck_editor_app.cpp:98,151`; `cyberdeck_app_storage.cpp:39`; `cyberdeck_editor_model.h:12` |
| Mensagens do app | `usage: image <path>`, `image: invalid path`, `image: directory unavailable`, `image: not found in directory`, `image: no supported image in directory`, `image: cannot open file`, `image: file larger than 5 MiB` | `cyberdeck_image_app.cpp:206-231,353-370,385-389` |
| `edit` mensagens | `edit: path required`, `edit: opened`, `edit: read failed`, `edit: no file`, `edit: confirm save as`, `edit: saved` | `cyberdeck_editor_app.cpp:87-168` |

Derivações que a matriz usa (sem pinar literais):
- `image` + 1 separador = 6 bytes de prefixo ⇒ **resolved máximo despachável = 256 − 6 = 250**;
  com espaço à esquerda o prefixo é 7 ⇒ 249; o cálculo nos testes usa
  `256 − prefix.size() − cwd.size() − (cwd == "/" ? 0 : 1)`.
- Como o composto nunca passa de 250, o teto de 256 de path do app e o de 256 do backend
  **deixam de ser binding** no ramo relativo; o binding é o orçamento de linha.
- 250 < 256 de linha: uma linha digitada >256 continua no baseline (`unknown command`).

#### 2. Como resolver sem I/O na task de UI (resposta ao despacho)

- A sessão **não** faz `stat`/`lstat`/`readlink`/`opendir`/`access`: compõe
  lexicalmente `cwd` (já validado e provado existente pelo `cd`) com o operando. O `cd`
  já garante, no momento do comando, `valid_virtual_path` (absoluto, sem `/sdcard`, sem
  alias), recusa de componente symlink (`has_symlink_component`, host) e `is_directory`
  (`cyberdeck_local_shell.cpp:933-1016`). Logo o cwd é confiável **por construção** e pode
  ficar obsoleto (diretório removido) sem que a sessão precise saber.
- A prova de confinamento/existência/regular/symlink/race continua **inteira no backend**:
  `cyberdeck_local_shell_opendir`/`open_readonly` aplicam `valid_virtual_path`,
  recusa do alias `sdcard`, `cat_relative_safe` (componente 1..255, sem `\`/`.`/`..`),
  `O_NOFOLLOW`/`openat` por componente e `fstat`/`S_ISREG`
  (`cyberdeck_local_shell.cpp:157-213,476-521,608-654`). Nenhum resolvedor novo e nenhum
  `realpath` na UI.
- **Comprovação exigida**: (i) sessão sem I/O — contrato estrutural na TU; (ii) backend real
  (raiz temporária) abrindo/listando o **topo não-namespace** (`/imagens`,
  `/imagens/a.bmp`), recusando `/sdcard/...`, `..`, >256 e symlink; (iii) no dispositivo, a
  cadeia integrada (`cd /imagens; image a.jpg` abre a imagem) — host **não** prova a abertura
  fim-a-fim porque `default_listing_ops` fixa `/sdcard` (`cyberdeck_image_list.cpp:17-19`).
- Limitação herdada e declarada: FATFS não oferece no-follow atômico POSIX; no host o
  `openat`+`O_NOFOLLOW` protege cada componente, no dispositivo vale o confinamento pela raiz
  (não há symlink em FATFS).

#### 3. Regra de decisão proposta (o `coder` implementa; testes abaixo a fixam)

- `DEC-REL-10`: ponto de reescrita inalterado — `session::execute_line`, depois de
  echo/log/history, dentro do ramo `dispatch_target::supervisor`, em variável `dispatched`
  usada **só** por `runtime.execute_line` (v1 `DEC-REL-01..04` continuam válidas).
- `DEC-REL-11` (novo): o ramo antigo (VFS) permanece **exatamente** como está quando o
  primeiro componente do cwd é `data` ou `system` (mesmos `resolve`, backend filesystem,
  tetos 16/64/256). Isso é o que mantém `POS-REL-07/08` e `NEG-REL-23/24` verdes — o coder
  **não** deve unificar os dois ramos num resolvedor genérico.
- `DEC-REL-12` (novo): ramo novo quando o primeiro componente do cwd **não** é um dos 5
  namespaces — inclui cwd `/` e qualquer diretório real (`/imagens`, `/fotos`, `/data2`).
  Composição = `cwd == "/" ? "/" + operand : cwd + "/" + operand`, aceita somente se:
  (a) primeiro componente do **composto** não é `apps|tmp|dev` (metadata) nem `sdcard`
  (alias físico); (b) cada componente do composto satisfaz a regra do próprio shell para
  caminho (1..255 B, sem `\`); (c) `operand_start + composto.size() <= 256`. Qualquer falha é
  pass-through. O nome do arquivo NÃO é limitado aqui: o app decide (≤128).
- `DEC-REL-13`: cwd cujo primeiro componente é `apps|tmp|dev` → sem reescrita (preserva
  `NEG-REL-12/13/14` da v1 e evita mensagem nova). Vale também para o primeiro componente do
  composto (ex.: cwd `/` + `tmp/a.bmp`), o que mantém paridade com o absoluto `/tmp/a.bmp`
  do ponto de vista de *fail-closed*.
- `DEC-REL-14`: `edit` intocado — só cwd exatamente `/data` (política fixa do editor,
  `cyberdeck_app_storage.cpp:39`); nenhum outro cwd reescreve `edit`.
- `DEC-REL-15`: whitelist continua explícita (`image`; `edit` com cwd `/data`); `music`,
  `cat`, `app`, `help`, `poweroff`, aliases e `edit save as` fora.
- `DEC-REL-16`: filtro de primeiro componente é **igualdade exata** com os nomes da tabela de
  namespaces, nunca prefixo (`/dev2`, `/data2`, `/imagens/dev` são físicos).
- `DEC-REL-17`: help/manifesto, README, `docs/ARCHITECTURE*`, `code-map.md` e
  `tests/manual/image-viewer-validation.pt-BR.md` deixam de afirmar a restrição
  `(only /data or /system)` / "cwd fora de namespace não é reescrito".

#### 4. Matriz `campo/limite -> ID -> setup/entrada -> resultado esperado`

Camadas: **S** = `test_shell_session` (sonda real capturando operando trim, shell local real
sobre `/tmp/opencode/session-harness`, runtime real); **P** = teste puro
(`test_image_list`/`valid_directory_path`/`split_image_path`); **B** = backend real
(`test_local_shell` com raiz temporária); **C** = contrato estrutural Python;
**D** = roteiro manual no Tab5. Setup comum: criar `…/imagens`, `…/imagens/sub`,
`…/imagens/dev`, `…/data2`, `…/dev2`, `…/fotos`, `…/data/...`, `…/system/assets` na raiz do
harness antes do `cd`.

**4.1 cwd (alvo da resolução)**

| ID | Setup/entrada | Esperado |
| --- | --- | --- |
| POS-REL2-01 | cwd `/`; `image a.jpg` | sonda recebe `/a.jpg` (S); `valid_directory_path("/")` e `split_image_path("/a.jpg")` verdadeiros (P) |
| POS-REL2-02 | cwd `/imagens`; `image a.jpg` (**caso do usuário**) | sonda recebe `/imagens/a.jpg` (S); hoje (940bee7) falha — prova da correção |
| POS-REL2-03 | cwd `/imagens`; `image sub/a.jpg` | `/imagens/sub/a.jpg` (S) |
| POS-REL2-04 | cwd `/fotos`; `image a.bmp` | `/fotos/a.bmp` (S) |
| POS-REL2-05 | cwd `/data/fotos/sub`; `image a.bmp` | `/data/fotos/sub/a.bmp` — preservado (`POS-REL-03` v1) |
| POS-REL2-06 | cwd `/system/assets`; `image logo.png` | `/system/assets/logo.png` — preservado (`POS-REL-05` v1) |
| POS-REL2-07 | cwd `/imagens/dev` (subdir real chamado `dev`); `image a.jpg` | `/imagens/dev/a.jpg` (S) — filtro é só 1º componente |
| POS-REL2-08 | cwd `/data2`; `image a.jpg` | `/data2/a.jpg` (S) — prefixo não é nome de namespace |
| POS-REL2-09 | cwd `/dev2`; `image a.jpg` | `/dev2/a.jpg` (S) — discrimina guard por prefixo |
| NEG-REL2-01 | cwd `/tmp`; `image a.bmp` | sem reescrita, sonda `a.bmp` (`NEG-REL-12` v1) |
| NEG-REL2-02 | cwd `/apps`; `image a.bmp` | sem reescrita (`NEG-REL-13` v1) |
| NEG-REL2-03 | cwd `/dev`; `image null` | sem reescrita (`NEG-REL-14` v1) |
| NEG-REL2-04 | cwd `/`; `image tmp/a.bmp` | sem reescrita (1º componente composto = metadata) ⇒ app `image: invalid path` (P) |
| NEG-REL2-05 | cwd `/`; `image apps/x.bmp` | sem reescrita |
| NEG-REL2-06 | cwd `/`; `image dev/null` | sem reescrita; proibido abrir `/dev/null` |
| NEG-REL2-07 | cwd `/`; `image sdcard/a.bmp` | sem reescrita (alias físico); app rejeita (`has_sdcard_prefix`) |
| NEG-REL2-08 | SSH `CONNECTED`; `image a.bmp` | `ssh_send_data` recebe `image a.bmp\n` verbatim (`NEG-REL-37` v1) |

**4.2 forma do operando (relativo único, travessia interna, bytes)**

| ID | Setup/entrada | Esperado |
| --- | --- | --- |
| NEG-REL2-09 | cwd `/imagens`; `image ../a.jpg` | sem reescrita (o clamp daria `/a.jpg`, que existe → caso discriminante) |
| NEG-REL2-10 | cwd `/imagens`; `image ./a.jpg` | sem reescrita |
| NEG-REL2-11 | cwd `/imagens`; `image sub/../a.jpg` | sem reescrita |
| NEG-REL2-12 | cwd `/imagens`; `image sub/` | sem reescrita (componente vazio à direita) |
| NEG-REL2-13 | cwd `/imagens`; `image ../../etc/passwd` | sem reescrita; nada fora da raiz SD |
| NEG-REL2-14 | cwd `/imagens`; `image /imagens/a.jpg` | operando idêntico (absoluto intocado) |
| NEG-REL2-15 | cwd `/`; `image /sdcard/a.jpg` | operando idêntico; app rejeita |
| NEG-REL2-16 | cwd `/imagens`; `image /` | operando idêntico |
| NEG-REL2-17 | cwd `/imagens`; `image a.jpg b.jpg` | sem reescrita (`NEG-REL-17` v1) |
| NEG-REL2-18 | cwd `/imagens`; `image` e `image   ` | sem reescrita; `usage: image <path>` |
| NEG-REL2-19 | cwd `/imagens`; `image "a.jpg"` | sem reescrita; aspas literais; app `image: invalid path` |
| NEG-REL2-20 | cwd `/imagens`; `image a\b.jpg` | sem reescrita (componente com `\` é inválido no backend, `cat_component_safe`) |
| NEG-REL2-21 | cwd `/imagens`; `image a b c d e f g h` | baseline `unknown command; type help` (8 tokens) |
| POS-REL2-10 | cwd `/imagens`; `image ..a.jpg` | `/imagens/..a.jpg` (nome iniciado por pontos ≠ traversal) |
| POS-REL2-11 | cwd `/imagens`; `image .a.jpg` | `/imagens/.a.jpg` |
| POS-REL2-12 | cwd `/imagens`; `image<TAB>a.jpg`, `image   a.jpg`, `  image a.jpg`, `image a.jpg   ` | operando trim `/imagens/a.jpg` em todos (prefixo original preservado) |

**4.3 limites (orçamento de linha, VFS preservado, app, backend)**

| ID | Setup/entrada | Esperado |
| --- | --- | --- |
| POS-REL2-13 | cwd `/imagens`; operando construído para `prefixo(6)+8+1+operando == 256` | reescreve; sonda recebe o composto; runtime handle |
| NEG-REL2-22 | mesmo fixture com 257 | sem reescrita; app `image: invalid path` — **não** `unknown command` |
| NEG-REL2-23 | cwd `/imagens`; composto de exatamente 256 (linha 262) | sem reescrita; `image: invalid path`; o teto de 256 do path do app segue inatingível por relativo |
| NEG-REL2-24 | linha digitada > 256 | baseline `unknown command; type help` (`NEG-REL-21` v1) |
| NEG-REL2-25 | cwd `/data`; componente de 65 B | sem reescrita (`NEG-REL-23` v1) — VFS preservado |
| POS-REL2-14 | cwd `/data`; componente de 64 B | reescreve (`POS-REL-07` v1) |
| NEG-REL2-26 | cwd `/data`; 16 vs 17 componentes | 16 reescreve, 17 não (`POS-REL-08`/`NEG-REL-24` v1) |
| POS-REL2-15 | cwd `/imagens`; dir real de 65 B e caminho composto com 17 componentes | reescreve (S) — ramo novo **não** aplica 16/64 do VFS (coerente com `cd`/`ls`, que aceitam componente ≤255) |
| POS-REL2-16 | cwd `/imagens`; nome de arquivo de 128 B com extensão | reescreve; `split_image_path` aceita (P) |
| NEG-REL2-27 | cwd `/imagens`; nome de 129 B | reescreve e o app rejeita (>128) ⇒ `image: invalid path`; proibido truncar |
| POS-REL2-17 | cwd `/imagens`; UTF-8 multibyte (`ação.jpg`) | bytes idênticos no composto, sem normalização; comprimento em **bytes** conta no orçamento |
| POS-REL2-18 | cwd `/imagens`; `A.JPG` | bytes preservados (sem case folding); app escolhe decoder por extensão |

**4.4 `edit` e política imutável do editor**

| ID | Setup/entrada | Esperado |
| --- | --- | --- |
| POS-REL2-19 | cwd `/data`; `edit a.txt` | `/data/a.txt` (`POS-REL-09` v1) |
| POS-REL2-20 | cwd `/data`; `edit sub/a.txt` | `/data/sub/a.txt` (`POS-REL-11` v1) |
| NEG-REL2-28 | cwd `/imagens`; `edit a.txt` | sem reescrita; sonda `a.txt` ⇒ editor abre `/data/a.txt` (política) |
| NEG-REL2-29 | cwd `/`; `edit a.txt` | sem reescrita (`NEG-REL-27` v1) |
| NEG-REL2-30 | cwd `/imagens`; `edit a.txt` com `/data/a.txt` inexistente | documento vazio, sem criação em `/imagens` |
| NEG-REL2-31 | cwd `/data`; `edit save`, `edit save as x.txt`, `edit save as confirm` | subcomandos reservados, sem reescrita (`NEG-REL-28/29/33` v1) |
| NEG-REL2-32 | cwd `/data`; `edit` | `edit: path required` (`NEG-REL-32` v1) |

**4.5 symlinks, cwd obsoleto e confinamento (host; FATFS não tem symlink)**

| ID | Setup/entrada | Esperado |
| --- | --- | --- |
| NEG-REL2-33 | cwd `/imagens`; `image link.jpg` (symlink → `/system/x.bmp`) | reescrita lexical `/imagens/link.jpg` (S); `open_readonly` recusa por `O_NOFOLLOW` (B) e o pin não lista o link (P); nenhum conteúdo do alvo lido |
| NEG-REL2-34 | cwd `/imagens`; depois do `cd`, renomear `imagens` e recriá-lo como symlink para `/system/assets`; `image logo.png` | reescrita ocorre; `openat`+`O_NOFOLLOW` falha no componente symlink (B) ⇒ fail-closed, nenhum arquivo de `/system` aberto |
| NEG-REL2-35 | `cd /imagens` quando `imagens` é symlink | `cd: invalid path`; cwd inalterado (`NEG-REL-19` v1) |
| NEG-REL2-36 | cwd `/imagens2` (existe), remover com `rmdir /imagens2`, depois `image a.jpg` | reescrita `/imagens2/a.jpg`; backend sem diretório ⇒ `image: directory unavailable`; nenhum estado residual |

**4.6 preservação de contexto e escopo (não regressão)**

| ID | Setup/entrada | Esperado |
| --- | --- | --- |
| NEG-REL2-37 | cwd `/imagens`; `image a.jpg` | echo exatamente `/imagens$ image a.jpg` (linha digitada) |
| NEG-REL2-38 | após 37; ↑ e `recent_events` | `image a.jpg` no histórico e no log |
| NEG-REL2-39 | `app image a.jpg` | sem reescrita; `usage: app …` |
| NEG-REL2-40 | `music queue musica` | sem reescrita (`NEG-REL-41` v1) |
| NEG-REL2-41 | `cat a.jpg` | comando local intocado |
| NEG-REL2-42 | runtime sem app `image`; cwd `/imagens`; `image a.jpg` | sem reescrita; `unknown command; type help` (`NEG-REL-04` v1) |
| NEG-REL2-43 | `Image a.jpg`, `image2 a.jpg` | sem reescrita (`NEG-REL-01/03` v1) |
| POS-REL2-21 | `image a.jpg` duas vezes em `/imagens` | mesmo resultado, sem estado residual (`POS-REL-10` v1) |

**4.7 contrato/documentação (o que ficou falso)**

| ID | Setup/entrada | Esperado |
| --- | --- | --- |
| NEG-REL2-44 | manifesto `cyberdeck.image_viewer`, golden `test_shell_help.cpp`, `IMAGE_USAGE` do contrato | texto **sem** `(only /data or /system)`; relativo descrito como "resolvido do cwd do shell" e absoluto no namespace virtual (só a **string** muda; `execute()` intocado) |
| NEG-REL2-45 | `README*.md`, `docs/ARCHITECTURE*.md` (`:94-105`), `code-map.md:2615` + matriz `REQ/AC->TEST` | sem afirmar restrição a `/data|/system`; descrevem ramo novo e pass-through de metadata/alias |
| NEG-REL2-46 | `tests/manual/image-viewer-validation.pt-BR.md` A1d/A2 | A1d deixa de esperar "caminho inválido" em `/`; A2 passa a abrir `/fotos/a.bmp`; incluir `/imagens` (item 4.9) |
| NEG-REL2-47 | contrato estrutural da TU da sessão | `cyberdeck_shell_session.cpp` sem `::stat(`, `lstat(`, `readlink(`, `opendir(`, `std::filesystem` (prova "sem I/O na UI"); com controle negativo |

**4.8 backend real (B): o caminho composto é o que o VFS aceita**

| ID | Entrada | Esperado |
| --- | --- | --- |
| POS-REL2-22 | `open_readonly(root,"/","/imagens/a.bmp",max,size)` | fd válido, `size` correto |
| POS-REL2-23 | `opendir(root,"/","/imagens")` | `DIR*` válido e listável |
| NEG-REL2-48 | `open_readonly(...,"/sdcard/a.bmp")` e `opendir(...,"/sdcard")` | falha (alias) |
| NEG-REL2-49 | `"/imagens/../x"` e `"/imagens//x"` | falha (traversal / componente vazio) |
| NEG-REL2-50 | path de 257 B | falha |
| NEG-REL2-51 | `open_readonly(...,"/imagens/link.bmp")` (symlink) | falha sem abrir o alvo |

Nota anti-duplicação: `test_local_shell.cpp:716-741` já prova que `open_readonly`/`opendir` aceitam
um **topo não-namespace** (`/visible-dir`) e recusam `/sdcard`, `..`, arquivo-como-dir e symlinks.
Por isso POS-REL2-22/23 e NEG-REL2-48/49 só precisam acrescentar a **forma exata** que a sessão
produz (`/imagens/<nome de imagem>` com extensão) e o caso do diretório de topo substituído por
symlink; o restante deve ser referenciado, não reescrito.

**4.9 dispositivo (D): única prova da cadeia integrada**

| Passo | Ação | Esperado |
| --- | --- | --- |
| D1 | `cd /imagens` + `image a.jpg` | imagem exibida; echo literal `/imagens$ image a.jpg`; `Esc` volta ao prompt |
| D2 | cwd `/` + `image fotos/a.bmp` | abre `/fotos/a.bmp` (substitui o A2 antigo) |
| D3 | cwd `/` + `image logo.png` após ter ido a `/system/assets` | resolve `/logo.png`; mensagem tipada se não existir — **nunca** "caminho inválido por cwd fora de namespace" |
| D4 | `cd /imagens` + `image ausente.jpg` | `image: not found in directory` (ou `no supported image`) e shell ativo |
| D5 | `cd /imagens` + `image ../a.jpg` | `image: invalid path`; nenhuma imagem |
| D6 | `image /imagens/a.jpg` (absoluto, mesmo cwd) | abre; caminho não rebaseado |
| D7 | `cd /apps` (e `/tmp`) + `image a.jpg` | `image: invalid path` |
| D8 | arquivo de 5 MiB exato em `/imagens` + `image grande.jpg` | abre; 5 MiB + 1 B ⇒ `image: file larger than 5 MiB` |
| D9 | `sys.info` antes/depois | uptime monotônico, `safe_mode=false`, `interrupted_boots 0`, sem panic |

#### 5. REQ/AC desta fase (substituem a v1 onde conflitam)

- `REQ-REL-01`/`AC-REL-01` (emendado): `image <rel>` resolve contra o cwd do shell, **incluindo
  `/` e qualquer diretório real do SD** (POS-REL2-01..09); cabe ao dispositivo provar a
  abertura.
- `REQ-REL-02`: absoluto byte-a-byte (NEG-REL2-14/15 e `NEG-REL-30` da v1).
- ~~`REQ-REL-03`~~ → **`REQ-REL-10`** (novo): metadata (`apps|tmp|dev`) e alias `sdcard` nunca
  são alvo de reescrita, nem como cwd nem como 1º componente do composto
  (NEG-REL2-01..07).
- **`REQ-REL-11`** (novo): o ramo `/data|/system` mantém exatamente a resolução anterior
  (16/64/256, backend filesystem) — POS-REL2-05/06/14, NEG-REL2-25/26.
- `REQ-REL-04`: `edit` só reescreve em `/data`; política imutável (POS-REL2-19/20,
  NEG-REL2-28..32).
- `REQ-REL-05`: nada expande acima de 256 nem degrada para `unknown command`
  (POS-REL2-13, NEG-REL2-22..24).
- `REQ-REL-06` (emendado): help/manifesto/README/ARCHITECTURE/code-map/roteiro coerentes com
  o novo escopo, derivando limites da fonte (NEG-REL2-44..46).
- `REQ-REL-07`: echo/log/history/SSH preservados (NEG-REL2-37/38, 08).
- `REQ-REL-08`: `.`/`..` pass-through (NEG-REL2-09..12).
- `REQ-REL-09`: `cat`/`music`/`app`/aliases/`edit save as` fora (NEG-REL2-31, 39..43).
- **`REQ-REL-12`** (novo): resolução 100% lexical na sessão (sem I/O na task de UI);
  confinamento/regular/symlink provados pelo backend (NEG-REL2-47, POS-REL2-22/23,
  NEG-REL2-48..51).

#### 6. Premissas e decisões abertas (não bloqueiam o `coder`)

- `A-REL-06`: o ramo novo **não** aplica os tetos 16/64 do VFS; usa o orçamento de linha e a
  regra de componente do próprio shell (≤255). Justificativa: `cd`/`ls` já aceitam esses
  diretórios e o requisito é "cwd de diretórios reais"; manter 64/16 ali reproduziria a mesma
  classe de gap (`/imagens/<dir 65 B>`). Se o coder preferir manter 64/16 no ramo novo,
  POS-REL2-15/16 falham → é decisão de comportamento e volta ao `developer`.
- `A-REL-07`: a tabela de namespaces é case-sensitive, FATFS pode não ser (`/DATA` compõe
  `/DATA/a.jpg`); a matriz só exige composição byte-preserving, não equivalência de caso —
  registrado como limitação host×device, não defeito.
- `A-REL-08`: `\` no nome não é reescrito (regra do backend); se o coder optar por permitir,
  o resultado continua fail-closed no app/backend, mas NEG-REL2-20 deve ser revisto com
  evidência, não removido.
- `A-REL-04` (v1) continua: asserções comparam o operando **trim**.
- Nenhum uso de Jev: as escolhas foram determinadas por fonte/regra do projeto.

#### 7. Sensibilidade obrigatória (evita repetir o defeito)

- Os novos POS (POS-REL2-01..04, 07..09, 13, 15) **devem falhar** no build `940bee7` (probe
  recebe o literal) e passar depois do segundo commit; o coder deve mostrar `antes → falha` e
  `depois → verde` usando os mesmos alvos. O caso-âncora é POS-REL2-02.
- Mutação mínima recomendada: (M1) remover o ramo novo → POS-REL2-02..04/07/09 falham;
  (M2) trocar igualdade por prefixo no filtro de namespace → POS-REL2-08/09 falham;
  (M3) aceitar `..` → NEG-REL2-09/11 falham; (M4) compor `sdcard`/metadata → NEG-REL2-04..07
  falham; (M5) remover o guard de orçamento → NEG-REL2-22 falha.

#### 8. Evidência desta entrada

- Somente leitura + um probe descartável em `/tmp/opencode/relprobe` (compila
  `cyberdeck_vfs_namespace.cpp` real; nenhum arquivo do repo criado/alterado). Sem `make`,
  sem build ESP-IDF, sem flash, sem ação em ambiente físico.
- Leituras: `cyberdeck_shell_session.cpp:65-161,540-740`; `cyberdeck_vfs_namespace.{h,cpp}`;
  `cyberdeck_local_shell.cpp:93-155,240-362,476-654,933-1016`; `cyberdeck_app_runtime.cpp:12-13,61-79,626-775`;
  `cyberdeck_image_app.cpp:30-58,206-231,301-389`; `cyberdeck_image_list.{h,cpp}`;
  `cyberdeck_image_formats.h`; `cyberdeck_app_storage.cpp:25-90`; `cyberdeck_editor_app.cpp:78-168`;
  `cyberdeck_shell_console.cpp:124-168`; `tests/host/keymap/test_shell_session.cpp:30-104,105-209,620-955`;
  `test_shell_help.cpp:441,1029`; `test_shell_help_contract.py:110-115`;
  `test_local_shell.cpp:716-741`; `Makefile:298-299,3220-3224`; `README.md:197-220`;
  `docs/ARCHITECTURE.md:94-105`; `code-map.md:2615`; `tests/manual/image-viewer-validation.pt-BR.md:55-72`.

#### 9. Saída e pendências

- **`cenarios_prontos: sim`** — matriz completa para o novo algoritmo/root-SD; nenhum blocker.
  O `coder` pode iniciar o segundo commit.
- Pendências: implementação + testes, alvos focados (`test_shell_session`, `test_local_shell`,
  `test_shell_help`, `test_shell_help_contract`, `test_image_list`, `test_editor_*`,
  `test_console_dispatch`), validação física D1–D9 e gates amplos com o `reviewer`.
- Riscos residuais: (1) host não prova abertura fim-a-fim (`default_listing_ops` fixa
  `/sdcard`) — D1 é obrigatório; (2) FATFS sem no-follow atômico; (3) texto de help/manual
  fica falso se `DEC-REL-17` não for executado; (4) drift da whitelist para apps futuros
  (débito adjacente, teste estrutural de `A-REL-05` v1).

### 2026-11-10 18:41 -03:00 - validação independente do 2º commit (root-SD): 9 alvos focados verdes, 1 gap de teste corrigido, 7 mutações

- Code state: `HEAD 940bee76e6b790bd2a3b7558f126f80835a3dccd` (`develop`), 13 arquivos
  versionados modificados, diff `db8da5da27d15ec3903a6da6564af1fa3778ca86717085232dbb0adf488b6b6c`
  + novo `tests/host/keymap/test_shell_session_contract.py` **não rastreado** (fora do `git
  diff`; hash próprio abaixo). `version.txt` 1.19.0, 0 tags. Hashes aferidos por mim e iguais
  aos do coder nas TUs de produção/teste: `cyberdeck_shell_session.cpp`
  `74c7e232762acbe654a8293e99e1a760e5ae2d30b011fe9fd79d4623fa7a6d87` (idêntico ao backup
  pré-mutação, confirmado por `sha256sum -c` após cada mutação),
  `test_shell_session.cpp` `f63cf6eb0075418dc664267d123d0074efc70d4f410c620bff6a04eb2835677e`,
  `test_local_shell.cpp` `bcba6a2c72f9875753706ea7b9379ef9eeba78d18ee8edd3a290422ea1b00917`,
  `cyberdeck_image_app.cpp` `10d16051fee632b7ab9094b887cc35f1416349288b332f98e4742d4f1af286d7`,
  `test_shell_session_contract.py` `6d8fe8f76ceac972bad478bdf1779d12ac9872fe2abb06d686ce8cbf06aabcef`
  (**meu**, após o endurecimento; o hash do coder era `11fb03ca…` com 9 mutações).
- Revisão independente da implementação (leitura, sem alterar produção): o roteamento é pelo
  **primeiro componente do cwd** (`:261-267`); `data|system` → `expand_in_vfs_namespace`
  (`:207-219`, mantém `resolve` + `is_filesystem_backend`, logo 16/64/256 da v1 intactos);
  `apps|tmp|dev` → `return false` (`:266`); todo o resto (inclui `/`) →
  `expand_under_sd_root` (`:224-235`) que compõe `cwd == "/" ? "/"+op : cwd+"/"+op` e exige
  `is_sd_card_target` (`:173-188`: 1º componente fora de metadata/`sdcard`, cada componente
  1..255 sem `\`/NUL/`.`/`..`) + `install_operand` (`:193-203`: orçamento
  `operand_start + resolved <= 256`). Guarda defensiva `cwd.front() != '/'` presente. Nenhum
  `stat/lstat/readlink/opendir/realpath/access/fopen/open/std::filesystem` na TU (grep = 0).
  `edit` continua só com `cwd == "/data"` (`:135-139`).
- **Caso âncora confirmado**: `test_shell_session.cpp:908-915` faz `cd /imagens` +
  `image a.jpg` e assere `image.last_operand == "/imagens/a.jpg"` **e** echo
  `/imagens$ image a.jpg`. Verde na execução independente.
- Cobertura da matriz v2 (verificação por ID, não por confiança na nota do coder): REL2
  explícitos = POS-01..04, 07..13, 15..18, 22/23 e NEG-01..07, 09..22, 27, 28, 33, 36, 37,
  39..41 (S) + 34/48..51 (B) + 47 (C). Casos que a v2 numerou como REL2 e ficaram sob o ID v1
  equivalente, por serem o **mesmo** caminho de código (não lacuna): POS-05/06 (`POS-REL-03/05`),
  POS-14 (`POS-REL-07`), POS-19/20 (`POS-REL-09/11`), POS-21 (`POS-REL-10`),
  NEG-08 (`NEG-REL-37`), NEG-24 (`NEG-REL-21`), NEG-25/26 (`NEG-REL-23/24`), NEG-29 (`NEG-REL-27`),
  NEG-31/32 (`NEG-REL-28/29/33/32`), NEG-35 (`NEG-REL-19`), NEG-42/43 (`NEG-REL-01/03/04`).
  Dominados e sem teste próprio (justificados): `NEG-REL2-23` (composto 256/linha 262 cai no
  mesmo ramo `> 256` do caso 257 — `NEG-REL2-22` já o cobre), `NEG-REL2-38` (histórico/log: mesmo
  helper de `NEG-REL-35/36`), `NEG-REL2-30` (editor com documento vazio: comportamento do app já
  fixado por `test_editor_*`, não pela sessão).
- **ERRATA da minha própria matriz v2 (não é defeito do coder)**: a linha `NEG-REL2-19` dizia
  "aspas ⇒ sem reescrita". Errado: `"a.jpg"` é operando relativo simples (aspas não são sintaxe),
  então a reescrita **acontece** — `test_shell_session.cpp:985-987` assere
  `/imagens/"a.jpg"`, e o app rejeita (`"jpg`" não é extensão) ⇒ `image: invalid path`. A
  asserção do coder é a correta e é fail-closed; fica registrada a correção da minha linha.
  Nada mais da matriz foi enfraquecido: `M3`(uma guarda) e `M5`(uma guarda) sobrevivem apenas
  porque existe uma **segunda** guarda equivalente (defesa em profundidade), não por asserção
  fraca — comprovado removendo ambas (`M3b`, `M5b`), que quebram.
- **Achado Low (defeito de teste, corrigido por mim e reexecutado)** — `test_shell_session_contract.py`:
  a lista `FORBIDDEN_TOKENS` tinha `"::stat("` e `"lstat("`, mas **não** detectava `stat(...)`
  sem qualificação — o formato em que a sonda seria realmente escrita — apesar de o docstring
  prometer "never call stat". Correção mínima: `FORBIDDEN_CALLS` (regex com lookbehind para não
  casar `shell_open_readonly(`), checagem no `check_forbidden_free` e mutação nova
  `struct stat info{}; stat("/", &info);`. Resultado: 9 → **10 mutações**, PASS exit 0, e prova de
  sensibilidade por injeção real na TU: com `stat(p, &info)` no arquivo o contrato falha com
  `FAIL: session translation unit calls a filesystem probe: ['stat(']` / `Error 1`; removida a
  injeção, volta a PASS com o hash `74c7e232…` restaurado.
- **Nenhum defeito de produção encontrado** nesta revisão. Riscos/comportamentos conferidos sem
  achado: cwd com barra final (rejeitado por componente vazio), `cwd /` + `data/...` (compõe
  `/data/...`, coerente), `edit` fora de `/data` (pass-through, política fixa), 65 B/17
  componentes no ramo root-SD vs 64/16 em `/data` (assimetria intencional, `A-REL-06`),
  `sdcard` só no 1º componente (`/imagens/sdcard/x` continua físico).
- Evidence (comandos meus, 18:38–18:41 -03:00; nenhum gate amplo, sem build/CI/flash/device):

  | Alvo | Exit | Resultado |
  | --- | --- | --- |
  | `make -C tests/host/keymap test_shell_session` | 0 | `370 checks, 0 failures` (rebuild às 18:41:03, pós-restauração) |
  | `test_shell_session_contract` | 0 | `PASS (10 mutations rejected)` — meu arquivo endurecido |
  | `test_local_shell` | 0 | `PASS: 1138 checks` (inclui `test_top_level_image_targets`) |
  | `test_shell_help` | 0 | `249 checks, 0 failures` |
  | `test_shell_help_contract` | 0 | PASS `TEST-HELP-WIRING-01` (8 mutações) |
  | `test_console_dispatch` | 0 | `28 checks, 0 failures` |
  | `test_image_viewer_contract` | 0 | `0 failures` |
  | `test_editor_runtime_contract` | 0 | `PASS: editor runtime contract` |
  | `test_image_list` | 0 | `1247 checks, 0 failures` |
  | `git diff --check` | 0 | limpo |
  | `python3 -m py_compile test_shell_session_contract.py` | 0 | OK |

- Mutação própria na TU de produção (backup `/tmp/opencode/rel2-tester-orig.cpp`, restaurado e
  `sha256sum -c` OK após **cada** linha; nenhuma alteração permanece):

  | Mutação | Falhas observadas |
  | --- | --- |
  | M1 `is_vfs_filesystem_root` por prefixo (`data*`/`system*`) | 1 → `POS-REL2-08` |
  | M2 remover guarda `first == "sdcard"` | 1 → `NEG-REL2-07` |
  | M3 remover `..` só de `is_plain_relative_operand` | 1 → `NEG-REL-09b` (redundância; ver `M3b`) |
  | M3b remover `..` das **duas** guardas | 4 → `NEG-REL2-09/11/13`, `NEG-REL-09b` |
  | M4 orçamento `>` → `>=` | 3 → `POS-REL2-13`, `POS-REL-06`, `NEG-REL-20b` |
  | M5 remover checagem de metadata no roteamento do cwd | 0 (redundante com `is_sd_card_target`) |
  | M5b remover `is_metadata_namespace(first)` de `is_sd_card_target` | 3 → `NEG-REL2-04/05/06` |
  | M6 `return false` no lugar da chamada do ramo root | build falhou (`-Werror=unused-function`) — mutação inválida, refeita em M6b |
  | M6b desativar `expand_under_sd_root` no topo | 23 → todos os POS-REL2 (bate com as 23 do coder em `940bee7`) |
  | M7 teto de componente 255 → 64 | 4 → `POS-REL2-15/16`, `NEG-REL2-27`, `POS-REL2-13` |
  | M8 permitir `\` | 1 → `NEG-REL2-20` |

- Contratos/docs conferidos por inspeção (não há asserção de máquina para prosa):
  `README.md:215-219` e `README.pt-BR.md`; `docs/ARCHITECTURE.md:94-108` e
  `docs/ARCHITECTURE.pt-BR.md:88-102` (dois ramos, `/data|/system` com 16/64 preservados);
  `code-map.md:3486,3489` (matriz REL2 + `test_top_level_image_targets` + contagem 1138);
  `tests/manual/image-viewer-validation.pt-BR.md` A1d corrigido, A1e novo (`cd /imagens`),
  A2 agora abre `/fotos/a.bmp`, fixture `/imagens/a.bmp`:47. Varredura
  `grep -rn "only /data or /system"` (fora de `build/` e `agent-state/`) = **0**.
- **Transição do help (v1 → v2)**: as entradas de 17:07/17:09 desta nota fixavam o texto
  `... resolves from the shell cwd (only /data or /system); ...` como correto. Essa frase está
  **descartada**: o manifesto agora diz `resolves from the shell cwd, including / and any real SD
  directory` (`cyberdeck_image_app.cpp:55-57`), com golden `test_shell_help.cpp` e `IMAGE_USAGE`
  do contrato reescritos e reconciliados — `249/0` e contrato PASS provam que golden e produção
  não divergem. Nenhuma outra afirmação das entradas antigas fica pendente por isso.
- Pendências (não executadas por desenho neste despacho): suíte agregada `make test`, cobertura e
  scope guard, `idf.py build` (o binário 1.19.0 físico anterior não representa este código; o SHA
  do firmware precisa ser rederivado), CI remota, validação física D1–D9 (D1 = `cd /imagens;
  image a.jpg` abre) e aceite humano. `test_image_stack_frame_contract` e
  `test_incremental_final_contract` continuam dependendo de build/objetos e ficam para o gate
  amplo do `reviewer`.
- Roteamento: o único item acionável (contrato sem `stat(`) foi corrigido e reexecutado por mim —
  **nada a devolver ao `coder`**. Próximo passo é o `reviewer` (gates amplos + build), depois a
  etapa de dispositivo.
- Supersedes or discards: substitui, como evidência vigente, os números de 18:24/`940bee7` desta
  nota (a matriz continua válida; o que muda é o código medido) e o hash/contagem de 9 mutações do
  contrato registrado pelo coder (`11fb03ca…`/9 → `6d8fe8f7…`/10). Não reabre nenhuma decisão
  `DEC-REL-*`/`A-REL-*`; registra a errata de `NEG-REL2-19`.

### 2026-11-10 18:44 -03:00 - adendo: code-map reconciliado com o contrato endurecido (novo snapshot)

- Motivo: meu endurecimento do contrato mudou a contagem de mutações de 9 para 10, e o `code-map.md`
  (linha da matriz shell/session) ainda dizia "9 mutações rejeitadas" — inconsistência de índice
  exigida pelo `AGENTS.md`. Editei **apenas** essa frase para "também detecta a forma de chamada não
  qualificada (`stat(`/`open(`); 10 mutações rejeitadas". Nenhum outro texto de doc/produção tocado.
- Novo snapshot (substitui o `db8da5da…` da entrada anterior, que ficou stale só por causa desta
  edição de documentação): `HEAD 940bee76…`; `git diff | sha256sum` =
  `02c8781978b92a470d01fe0ca1ea7cbf3d3358e1bd65746a0b04f9a7604ff65b`; não rastreado
  `test_shell_session_contract.py` = `6d8fe8f7…`; TU de produção `cyberdeck_shell_session.cpp` =
  `74c7e232…` (**inalterada** por mim).
- Reexecutado após a edição: `test_shell_session_contract` exit 0 (PASS, 10 mutações) e
  `test_image_viewer_contract` exit 0 (é o contrato que lê `code-map.md`); `git diff --check` exit 0.
  Os demais alvos focados não leem `code-map.md` nem foram tocados, então os resultados de 18:38–18:41
  seguem válidos para o mesmo código de produção.
- Supersedes or discards: substitui o identificador de snapshot (`db8da5da…`) da entrada de 18:41;
  conteúdo técnico, achados e mutações permanecem os mesmos.

### 2026-11-10 18:48 -03:00 - revalidação do orçamento com sufixo: asserts vivos, achado do reviewer não reproduzível no pré-fix

- Snapshot: `HEAD 940bee76e6b790bd2a3b7558f126f80835a3dccd`; `git diff | sha256sum` =
  `21cd97d32fc8b66edeac80d8af64d3597bcfcdafec56e86750ac172468197a11`; 13 arquivos versionados
  modificados + `tests/host/keymap/test_shell_session_contract.py` não rastreado
  (`95ce366f34b96e91a3d8a8ec4c24df63979bbbbf3ca8379abf8fe71d9bfdf270`). Hashes conferidos por mim
  e **iguais aos do coder** de 18:46: `cyberdeck_shell_session.cpp` `563c1e99…`,
  `test_shell_session.cpp` `a62701ed…`, contrato `95ce366f…`. Meu endurecimento de 18:41
  (`FORBIDDEN_CALLS`/10 mutações) foi preservado no contrato. `git diff --check` exit 0.
- Cálculo validado na fonte: `install_operand` (`:193-205`) recebe `operand_end`, calcula
  `suffix = line.size() - operand_end`, exige `operand_start + resolved.size() + suffix <= 256`
  e **acrescenta** o sufixo (`rewritten.append(line.data() + operand_end, suffix)`); os dois ramos
  (`:207-219`, `:224-236`) propagam `operand_end`. O sufixo só pode conter espaços/tabs, porque o
  segundo argumento continua rejeitado antes (`find_first_not_of(" \t", operand_end) != npos →
  false`), e ambos os apps fazem `trim` do `args` (`cyberdeck_image_app.cpp:209`,
  `cyberdeck_editor_app.cpp:86`) — logo preservar o tail é semanticamente inerte e apenas torna o
  orçamento exato.
- Asserts validados como **vivos** (mutação temporária na TU, backup `/tmp/opencode/rel2b-orig.cpp`,
  restaurado e `sha256sum -c` OK):
  - **A (bug que a correção impede: preserva o sufixo e não o conta)** → 2 falhas:
    `NEG-REL2-22b: a final line of 257 bytes is passed through, never truncated` **e**
    `NEG-REL2-22b: the oversized expansion never degrades to unknown command`. Prova que a segunda
    asserção (a que fala em `unknown command`) discrimina de verdade a variante perigosa.
  - **B (código exatamente anterior ao fix, hash `74c7e232…`) → 1 falha apenas**: a do operando
    literal; **nenhuma menção a `unknown command`** na saída. `POS-REL2-13b` **passou** nessa
    mutação.
- **Correção de severidade (Info, sem defeito de produção)** — o achado "blocking REQ-REL-05" do
  reviewer afirma que, no snapshot revisado, "a linha efetivamente enviada ao runtime tem 257
  bytes" e degrada para `unknown command`. Isso **não se reproduz**: o `install_operand` de
  `74c7e232` (estado de 18:43, conferido no backup) **descartava** o sufixo — o corpo era
  `if (operand_start + resolved.size() > 256) return false; ... append(line.data(), operand_start);
  append(resolved);` — então a linha despachada era sempre `prefixo + resolved ≤ 256` e a
  degradação descrita nunca ocorreu. O que existia era uma inconsistência de fidelidade (o tail
  digitado era truncado em silêncio). A correção do coder é **correta, mais estrita e bem-vinda**
  (orçamento passa a contar o que é realmente enviado, sem truncar), mas a justificativa de
  severidade blocking não se sustenta; registro o fato medido para o histórico não carregar a
  alegação não verificada. Nenhuma ação para o `coder`.
- Observação de cobertura: `POS-REL2-13b` (total 256 com sufixo) **não** distingue pré-fix de
  pós-fix; o caso que carrega a regressão é `NEG-REL2-22b` (257). A preservação byte-a-byte do
  tail não é observável pelo app (o probe apara o operando, `A-REL-04`); ela fica pinada pelo
  contrato estrutural (fragmentos `suffix`/`append(line.data() + operand_end, suffix)`) e o que
  importa no comportamento — despacho × pass-through na fronteira — está coberto pelos dois
  casos. Limitação aceita, não lacuna material.
- Evidence (minhas, 18:46–18:48 -03:00; sem suíte ampla, cobertura, build, CI ou flash):

  | Comando | Exit | Resultado |
  | --- | --- | --- |
  | `make -C tests/host/keymap test_shell_session` | 0 | `375 checks, 0 failures` (rebuilt 18:48, fonte restaurada) |
  | `test_shell_session_contract` | 0 | `PASS (10 mutations rejected)` |
  | `test_shell_app` (também linka a TU da sessão) | 0 | `PASS: shell application (288 checks)` |
  | `test_shell_help` | 0 | `249 checks, 0 failures` |
  | `test_shell_help_contract` | 0 | PASS (`8 mutations rejected`) |
  | `test_console_dispatch` | 0 | `28 checks, 0 failures` |
  | `git diff --check` | 0 | limpo |
  | mutação A / mutação B (acima) | 2 | 2 falhas / 1 falha (evidência de sensibilidade) |

- Pendências inalteradas: suíte agregada/cobertura, `idf.py build` (binário 1.19.0 físico anterior
  não representa este código; SHA a rederivar), CI e validação física D1–D9
  (`cd /imagens; image a.jpg` abre). Nada a devolver ao `coder`.
- Supersedes or discards: substitui como evidência vigente as entradas de 18:41 e 18:44
  (370 → 375 checks; TU `74c7e232…` → `563c1e99…`; diff `02c87819…` → `21cd97d3…`). Mantém
  fechado o achado Low do contrato (agora preservado pelo coder, 10 mutações) e registra a
  correção de severidade do achado do reviewer sem reabrir escopo nem `DEC-REL-*`/`A-REL-*`.

### 2026-11-10 18:57 -03:00 - validação física no Tab5 (OTA 1.19.0 root-SD): S1..S6 medidos; evidence_kind = medido

- Snapshot de código inalterado desde a revalidação de 18:48: `HEAD 940bee76e6b790bd2a3b7558f126f80835a3dccd`,
  `git diff | sha256sum` = `21cd97d3…1a11`, `cyberdeck_shell_session.cpp` `563c1e99…`,
  `test_shell_session.cpp` `a62701ed…`, contrato `95ce366f…`. Ou seja, o firmware testado corresponde
  ao diff revisado (nenhuma edição minha em produção/testes neste despacho).
- Binário conferido localmente antes do envio: `build/cyberdeck5.bin` **2.806.416 B**, SHA-256
  `d6145cf5d88cd2404b9db4d96bd684e75f7e2d168d08fd74f008e14ad170d75e`, `version.txt` 1.19.0 —
  idêntico ao autorizado. `~/.config/cyberdeck5/ota.key` presente (0600, conteúdo nunca lido/impresso).
- Cadeia de atualização (OTA autenticada, autorizada no despacho; modo `--silent`, sem interação física):
  - antes: `sys.info` ⇒ `fw_version 1.19.0` (build defasado), `uptime 01:35:52`, `safe_mode false`,
    `interrupted_boots 0`; `GET /ota/status` (porta **8080**, não 80) ⇒ `state idle`,
    `running_version 1.19.0`, `running_slot 4325376`, `running_valid true`.
  - `python3 tools/update_firmware.py --host 192.168.68.129 --firmware build/cyberdeck5.bin --silent`
    | exit 0 | `{"state":"activating"}` + `Device booted firmware 1.19.0`.
  - depois: `/ota/status` ⇒ `running_slot 8519680` (**slot mudou**, ota_1), `running_valid true`;
    `sys.info` ⇒ `fw_version 1.19.0`, `uptime 00:00:21`, `safe_mode false`, `interrupted_boots 0`.
  - Mesma versão (1.19.0 → 1.19.0) **foi aceita**: o servidor OTA valida projeto, formato
    MAJOR.MINOR.PATCH, tamanho, HMAC e igualdade da versão do header com a do binário
    (`cyberdeck_ota.cpp:182-185,519-527`), sem guarda de "versão igual à em execução" — a contingência
    de parada do despacho não foi necessária. Nenhum flash USB/bootloader, nenhum reset manual.
- Fixtures (todas minhas, 246 B, BMP 8x8 24-bit; CRC32 reconferido pelo `fs.write`):
  `/imagens/rel2v-1811-a.bmp` (crc 4251164757), `/rel2v-1811-root.bmp` (crc 2561381863),
  `/fotos/a.bmp` (crc 1227728257). Estado prévio: `/imagens` **já existia** com 21 JPGs de usuário
  (preservados, nada sobrescrito); `/fotos` **não existia** (`ls fotos` ⇒ `ls: cannot open directory`,
  `cd fotos` ⇒ `cd: invalid path`) e foi criado só para o cenário S4.
- Cenários medidos (comandos pela ponte USB; `term.dump`/`ui.dump`; nenhum monitor paralelo):

  | Passo | Ação | Resultado observado |
  | --- | --- | --- |
  | S1 (âncora) | `cd imagens` → `/imagens$`; `image rel2v-1811-a.bmp` | echo `/imagens$ image rel2v-1811-a.bmp` (linha digitada, **não** expandida); viewer com título `rel2v-1811-a.bmp`, indicador `22/22` e hint `left/right browse  Esc close`; `Esc` devolveu `/imagens$` sem erro |
  | S2 absoluto | `image /imagens/rel2v-1811-a.bmp` (mesmo cwd) | echo literal do absoluto; viewer `rel2v-1811-a.bmp` `22/22` — sem rebase |
  | S3 traversal (discriminante) | `image ../rel2v-1811-root.bmp` em `/imagens` | `image: invalid path` no terminal e **nenhum** chrome de viewer (título/`i/N`/hint ausentes); o alvo existe em `/rel2v-1811-root.bmp`, então o clamp teria aberto — prova que `..` não é expandido |
  | S4 cwd `/` | `cd /` → `/$`; `image fotos/a.bmp` | echo `/$ image fotos/a.bmp`; viewer `a.bmp` `1/1` + hint — resolveu `/fotos/a.bmp` |
  | S5 metadata | `cd /apps` → `/apps$`; `image rel2v-1811-a.bmp` | `image: invalid path`; nenhum chrome de viewer — fail-closed |
  | S6 editor (opcional, só leitura) | `cd /imagens`; `edit rel2v-1811-a.bmp` | `edit: opened` (documento vazio lido de `/data/rel2v-1811-a.bmp`, isto é, operando **não** reescrito; se tivesse sido reescrito o app abriria o BMP e responderia `binary, invalid, or oversized`); `Esc` fechou, nada digitado/salvo; `ls /data` permaneceu com os 7 arquivos preexistentes |
  | Estado | `sys.info` após os cenários | `uptime 00:02:26` (mesmo boot desde a OTA), `safe_mode false`, `interrupted_boots 0`, heap livre ~31,38 MB; nenhum reboot/panic |

- Limpeza verificada: `rm /imagens/rel2v-1811-a.bmp`, `rm /rel2v-1811-root.bmp`, `rm /fotos/a.bmp`,
  `rmdir /fotos`; `ls imagens` voltou a **21** entradas sem `rel2v`; `ls` da raiz sem
  `rel2v-1811-root.bmp` e sem `fotos`; `/data` inalterado. Nenhum dado de usuário tocado.
- Limitações desta validação: injeção pela ponte USB (`ui.type`/`ui.escape`), não pelo teclado físico;
  a presença do viewer foi provada por `ui.dump` (título/posição/hint), sem inspeção de pixels; um único
  boot; os 21 JPGs do usuário foram apenas listados (nenhum decodificado por mim).
- Observação (Info, **pré-existente**, fora do escopo desta entrega): a partir de `/apps`, `cd imagens`
  leva a `/apps/imagens` (o `cd` aceita subcaminho relativo dentro de namespace de metadata sem validar
  o disco). `cyberdeck_local_shell.cpp` não está entre os 13 arquivos modificados, então o
  comportamento não vem deste diff; ali `image` continua pass-through (`image: invalid path`), ou seja,
  falha fechada. Sem ação; apenas registro para quem for mexer em `cd` no futuro.
- Conclusão do recorte físico: `REQ-REL-01`/`AC-REL-01` (relativo no cwd real), `REQ-REL-02` (absoluto
  intacto), `REQ-REL-08` (traversal), `REQ-REL-10` (metadata) e `REQ-REL-04` (política do editor) com
  `evidence_kind: medido`. Pendente de outro papel: gates finais do `reviewer` (suíte agregada,
  cobertura/scope guard, CI remota) — o item de dispositivo do plano está cumprido.
- Supersedes or discards: complementa (não substitui) as validações host de 18:41/18:48; encerra a
  pendência "validação física D1–D9" registrada nelas para os cenários S1–S6 e mantém como pendente
  apenas o gate amplo/CI do `reviewer` e o aceite humano.
