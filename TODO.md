# TODO

Open work, by milestone. The milestones and their items are the same in
every Turborel driver, and each item names the rows of
[CONFORMANCE.md](CONFORMANCE.md) it marks done. An item covers only the
rows CONFORMANCE.md still marks "not yet"; one whose rows are all done
leaves this file, and git keeps its history. How the driver is built is
in [RULES.md](RULES.md).

Code never cites this file (R-DOC-5).

## Turborel 0.1.0's connecting

What a connection says as it signs in, and how it is refused, as
Turborel's main at 3a07189e has them, once turborel-c gives each:

- The database and the role a connection names, by setting, URI and
  environment, Hello's tails 21 and 22 and ChangeUser's 22, and Reset
  setting the role again: P-TAIL-21, P-TAIL-22, P-CAP-24, P-CAP-25,
  P-HELLO-3, P-HELLO-4, P-RESET-3, P-CHUSER-4, C-OPT-24, C-OPT-25,
  C-OPT-26, C-URI-3, C-URI-4.
- The user's default role passed over, Notice 01T03: P-OPEN-9, P-ERRN-7.
- A refusal before Hello, and 08T01, never retried and ending failover:
  P-OPEN-10, P-OPEN-11, P-ERRN-8, C-HOSTS-9.
- TLS 1.3 alone unless told, and the key exchange groups: C-CONN-16,
  C-OPT-22, C-OPT-23.
- A client certificate and key held in memory: C-CONN-17.
