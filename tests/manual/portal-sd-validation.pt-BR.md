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
(`close_policy::should_retry_now` + `s_close_state`) enquanto o último resultado
não for `complete`, então a recuperação não depende de o botão estar visível;
essas retentativas refazem a tela e os gates mas não reanunciam a falha no
terminal (nem a mensagem genérica nem o detalhe `portal: falhou: <owner>`), para
um defeito persistente não escrever uma linha por segundo.

**Limitação declarada:** a falha não é injetável de fora. O caminho de pendência
depende de o `bsp_display_lock` expirar ou de um owner falhar no dispositivo, e
nem a ponte serial nem o site têm acesso a esse ponto. A garantia vem de três
evidências indiretas, que são as que este roteiro exige registrar quando o
cenário ocorrer por acaso: `test_portal_handoff` (política de 4 entradas e
retentativa até `complete`), `test_portal_lifecycle_contract.py` (publicação
única do resultado, retentativa no ramo ocioso, tela antes de liberar o app) e
o log `portal pending surface could not be shown` quando o lock não responde.
Enquanto não houver ocorrência real, P5 permanece **não exercitado no
hardware**; não trate esse item como aprovado por inspeção.

## Limites conhecidos

- A ponte USB permanece ativa durante o portal (canal de recuperação e
  diagnóstico); ela não acessa o SD porque o gate está fechado.
- Se qualquer passo do handoff falhar e a reabertura do SD for recusada, o
  aparelho fica com o SD fenced (fail-closed) e exige reinício — a tela mostra
  `Portal indisponivel - restauracao necessaria`.
