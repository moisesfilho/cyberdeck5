# Portal SD pela LAN — roteiro de validação manual

Validação em dispositivo do app `cyberdeck.portal` (fw 1.20.0 ou superior).
Use uma **pasta nova** no cartão para upload; não apague nem sobrescreva dados
existentes.

## Pré-condições

- Tab5 no Wi-Fi com IP (`python3 tools/cyberdeck_cli.py --port /dev/ttyACM0 wifi.status`).
- `version.txt` do binário gravado é o que está no aparelho (`sys.info`).
- O cartão SD está montado e o shell local responde `ls`.

## P1 — abrir

1. `python3 tools/cyberdeck_cli.py --port /dev/ttyACM0 ui.type "portal"`.
2. A tela deve mostrar `Portal SD - Acesso pela LAN`, o endereço `IP:8081` e um
   código de seis caracteres, além do botão **Fechar**.
3. `screen.dump` e `ui.dump` mostram a mesma tela (o portal é filho de `s_menu`).
4. `GET http://<IP>:8081/portal` responde `200`; as portas 80 (HTTP normal) e
   8080 (OTA) ficam fechadas enquanto o portal está aberto.

## P2 — site

5. No navegador, abra `http://<IP>:8081/portal` e digite o código da tela.
6. A listagem mostra a raiz do cartão; entrar em `portal-test-<hora>` e baixar
   um arquivo.
7. Enviar um arquivo novo: a resposta é `Saved and SHA-256 verified`; repetir o
   mesmo nome é recusado (`409`) — nunca há sobrescrita.
8. Código errado é recusado; sem login, `/portal/list` responde `401`.
9. **Nova pasta**: digitar um nome e usar "Criar pasta" (o campo "Nova pasta"
   ao lado de "Enviar arquivo"). A primeira vez responde `201`; repetir o mesmo
   nome responde `409`; nome com `/` ou `..` é recusado no navegador.

## P3 — fechar (físico)

10. Toque em **Fechar** (ou Enter físico). Cliques sintéticos e teclado remoto
   ficam bloqueados durante o portal por desenho.
11. A tela some, o listener `:8081` cai e o HTTP normal (porta 80) volta.
12. `sys.info` continua com uptime monotônico (sem reboot) e
    `ui.type "ls /portal-test-<hora>"` lista o arquivo enviado — prova de que o
    SD voltou aos serviços normais.

## P4 — reabrir sem reiniciar

13. Depois do P3, execute `portal` de novo: a tela deve abrir com um **código
    novo**; o código anterior é recusado (`401`) e o login com o novo responde
    `200`.
14. Feche novamente e confirme `sys.info` com uptime monotônico, porta 80 de
    volta e `:8081` fora.

## P5 — fechamento pendente (recuperação)

Se algum owner não voltar, a tela fica em `Portal pendente` com **Fechar**
reabilitado e o terminal mostra o motivo (ex.: `portal: falhou: log`). Toque em
**Fechar** de novo: a mesma sequência é repetida para os owners pendentes, sem
reboot. Só quando tudo volta a tela some, o site cai e o SD reabre. Além do
toque, o próprio worker repete o fechamento a cada 1 s
(`close_runner::runner::due`/`publish` + `s_close_runner`) enquanto o último
resultado não for `complete`, então a recuperação não depende de o botão estar visível;
essas retentativas refazem a tela e os gates mas não reanunciam a falha no
terminal (nem a mensagem genérica nem o detalhe `portal: falhou: <owner>`), para
um defeito persistente não escrever uma linha por segundo.

### P5.1 — reexercitar a recuperação sob demanda (build de diagnóstico)

A falha real depende do dispositivo, mas o caminho pode ser exercitado de forma
determinística com a injeção de diagnóstico:

1. Compile com o opt-in sem tocar no build de release:

   ```bash
   DIAG=/tmp/opencode/cyberdeck5-build-diag
   mkdir -p "$DIAG"
   echo 'CONFIG_CYBERDECK_PORTAL_FAULT_INJECTION=y' >> "$DIAG/sdkconfig"
   idf.py -B "$DIAG" -DSDKCONFIG="$DIAG/sdkconfig" build
   idf.py -B "$DIAG" -DSDKCONFIG="$DIAG/sdkconfig" -p /dev/ttyACM0 flash
   ```

   Mantenha o diretório de build **fora do repositório**: `build-diag/` dentro
   da árvore deixou ~3.2 mil arquivos gerados não ignorados e sujou a identidade
   do snapshot (observado em 02/dez/2026). `build-diag/` está no `.gitignore`
   como rede de segurança, mas o caminho externo é o recomendado.

   O `SDKCONFIG` precisa ir como variável do CMake (`-DSDKCONFIG=...`). Exportá-la
   como variável de ambiente **não** é honrado pelo `idf.py`: o build usa
   `./sdkconfig`, a opção fica desligada e o binário sai idêntico ao de release
   (foi observado em 02/dez/2026). Confira que o binário de diagnóstico é maior e
   que `riscv32-esp-elf-nm -C "$DIAG/cyberdeck5.elf" | grep debug_arm_close_fault`
   encontra o símbolo.

   O padrão é `n`: um build de release não tem o comando nem o gancho (confira
   com `riscv32-esp-elf-nm -C build/cyberdeck5.elf | grep debug_arm_close_fault`
   no build normal — não deve haver símbolo).
2. Abra o portal normalmente.
3. Arme a falha no gate que se quer ver falhar:

   ```bash
   python3 tools/cyberdeck_cli.py portal.debug_fail surface --count 2
   # resposta: {"gate":"surface","remaining":2}
   ```

   Gates: `listener`, `gate`, `restore`, `surface`. `--count` aceita **apenas
   dígitos decimais** de 0 a 999999 (`-1`, `1.5`, `1e3`, `+1` são recusados com
   `invalid_payload`); `--count 0` desarma. A injeção se desarma sozinha depois
   do último uso.
4. Toque em **Fechar**. A tela mostra `Portal pendente` e o terminal registra o
   motivo; o worker repete a cada 1 s até o gate passar, sem reboot e sem
   segundo toque.
5. Evidência esperada: linha `portal: nao foi possivel fechar a tela; toque em
   Fechar para tentar de novo` no `term.dump`, `:8081` fora depois do sucesso,
   `:80` e `:8080` de volta, uptime monotônico, `interrupted_boots=0` e o shell
   local listando o SD.
6. Grave de novo o build de release (`idf.py -p /dev/ttyACM0 flash`) antes de
   qualquer validação de release: o binário de diagnóstico nunca é a referência.

Validação do próprio argumento em 02/dez/2026 (build diagnóstico ativo, fw
1.21.0): `-1`, `1.5`, `1e3` (1000.0), `1000000` e `"2"` como string respondem
`count must be 0..999999`; `0` desarma (`gate: none`) e `999999` é aceito —
limite inclusivo. Sem o `-DSDKCONFIG` correto o binário saía idêntico ao de
release e o comando respondia `unknown_type`; foi assim que o erro apareceu.

Execução registrada em 02/dez/2026 (fw 1.21.0 + injeção): `surface --count 2`,
um toque em Fechar, `Portal pendente` por ~1–2 s, recuperação automática,
`:8081` fora, `:80`/`:8080` de volta, uptime monotônico, `interrupted_boots=0`
e `ls /` funcionando. O release 1.21.0 (opção desligada) responde
`unknown_type` ao comando, como esperado.

**Cobertura:** o caminho de pendência e a recuperação automática estão
exercitados (P5.1, com a injeção de diagnóstico) e testados no host em
`test_portal_close_runner` — política de 4 entradas, cinco falhas seguidas sem
consumir a retentativa, recuperação liberando o app uma única vez e nova sessão
sem estado pendente — e em `test_portal_lifecycle_contract.py` (publicação
única, retentativa no ramo ocioso, tela fechada antes de liberar o app, injeção
sempre atrás de Kconfig).

**Limitação declarada (permanece):** a falha *do próprio* `bsp_display_lock`
não é reproduzida — a injeção substitui o resultado do gate depois de ele ter
rodado de verdade, o que exercita o caminho de pendência com os mesmos efeitos
colaterais, mas não força o lock do LVGL a expirar. Uma ocorrência real de lock
expirado continua sendo a evidência que falta para esse recorte específico.

## Limites conhecidos

- A ponte USB permanece ativa durante o portal (canal de recuperação e
  diagnóstico); ela não acessa o SD porque o gate está fechado.
- Se qualquer passo do handoff falhar e a reabertura do SD for recusada, o
  aparelho fica com o SD fenced (fail-closed) e exige reinício — a tela mostra
  `Portal indisponivel - restauracao necessaria`.
