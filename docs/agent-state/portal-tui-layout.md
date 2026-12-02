# portal-tui-layout

- Status: manual_validation
- Date: 2026-12-02
- Risk profile: low
- Approved plan: `docs/agent-state/portal-tui-layout/planner.md`

## Objective and criteria

Dar ao portal SD uma aparência de aplicação TUI, com fonte monospace e melhor
aproveitamento da tela, preservando a usabilidade.

- **AC-PORTAL-TUI-01:** monospace local, hierarquia legível, foco visível e sem
  recursos externos. Código/contrato e navegador headless passam; usuário
  reportou que o visual ficou ótimo (`evidence_kind: relato`).
- **AC-PORTAL-TUI-02:** layout fluido sem overflow, incluindo os viewports
  planejados 1280×800 e 390×844. Chrome headless mediu 768/1024/1440 e
  320/360/414/500 px sem overflow. Os dois tamanhos exatos do aceite não foram
  medidos; permanece `manual_validation: pending`.
- **AC-PORTAL-TUI-03:** preservar login, navegação, download, upload, criação de
  pasta e erros. Contrato estrutural passou; o usuário relatou ter validado
  todas as funcionalidades (`evidence_kind: relato`), sem registro medido de
  cada fluxo; não é tratado como critério manual satisfeito.

## Result

Layout web do portal atualizado para estética TUI. Revisão de código aprovada;
gates locais passaram. Código foi compilado e gravado no Tab5, com boot normal.
A tarefa permanece em `manual_validation` até obter evidência medida dos dois
viewports específicos e dos fluxos funcionais que ainda não tenham evidência
verificável.

## Changes

- `components/cyberdeck/src/apps/portal/cyberdeck_portal_http.cpp`: apenas
  apresentação HTML/CSS do literal `k_page`; script, endpoints, handlers e CSP
  preservados.
- `tests/host/keymap/test_portal_http_contract.py`: cobertura de layout,
  viewport, tipografia, endpoints e preservação funcional.
- `code-map.md`: mapa do portal atualizado.

## Validation

Snapshot revisado: base HEAD `09e2d0c23f10cb932f7ec000bc554f33728800f6`
(`develop`) + diff da entrega SHA-256
`f017d24c07aba374be0385383b67520afc9bfe32789ef5c14bf6ce5aebe2d87f`.

- `make -C tests/host/keymap test_portal_http_contract`: PASS.
- `make -C tests/host/keymap clean test`: PASS.
- Rodada com `CXXFLAGS='-std=c++17 -Wall -Wextra -Werror -O0 --coverage'`:
  PASS; gcovr: 87,3% linhas / 94,1% funções / 56,7% branches, acima dos mínimos
  80/90/50; `coverage_scope_guard.py`: PASS (129 cobertos, 25 allowlisted).
- `test_app_runtime_tsan`: PASS (234 checks); Ruff, `git diff --check`,
  `verify_lv_symbol_codepoints_strict` e `poweroff_link_guard.py`: PASS.
- `source ~/esp/esp-idf/export.sh && idf.py build`: PASS, ESP-IDF 6.1,
  ESP32-P4. Build isolado do reviewer: 2.904.880 B, 31% livre.
- Tab5: firmware 1.21.0 gravado por USB; imagem gravada SHA-256
  `1d999d5fd520c3cca7c048a134acbd936b1871409ce03ab667e7b4de40a477aa`.
  Boot normal, SD montado, Wi-Fi conectado, `safe_mode=false`,
  `interrupted_boots=0`, sem panic na captura.
- Usuário confirmou visual “ótimo” e relatou validação de todas as
  funcionalidades. Evidência `relato`, não medição por fluxo.
- Não executados: CI remoto e medição física dos viewports exatos
  1280×800/390×844. O reviewer final aprovou sem blockers; não aprovou essa
  validação manual pendente.

## Decisions

- O HTML/CSS usa fonte de sistema; não foram adicionadas fontes/CDNs nem mudanças
  de CSP.
- A melhoria opcional de browser headless na CI fica deferida; não é bloqueadora
  para o escopo aprovado.
- Alteração preexistente `docs/agent-state/usb-sd-mass-storage/coder.md` foi
  preservada e não pertence ao commit desta tarefa.

## Residual risks

- Confirmação quantitativa ainda pendente nos viewports exatos do aceite.
- A fala do usuário sobre os fluxos fica registrada como relato, não como
  medição reproduzível. A tarefa não será marcada `completed` até haver evidência
  manual mensurável aceita.

## References

- Plano: `docs/agent-state/portal-tui-layout/planner.md`
- Notas de execução: `docs/agent-state/portal-tui-layout/coder.md`,
  `docs/agent-state/portal-tui-layout/tester.md`,
  `docs/agent-state/portal-tui-layout/reviewer.md`
- Teste: `tests/host/keymap/test_portal_http_contract.py`
- Build/boot logs: `/tmp/opencode/portal-tui-*.log`
