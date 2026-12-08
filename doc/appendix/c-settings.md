# Appendix C: Settings

[Contents](README.md)

Every connection setting: its name, the same in `turborel::options`, a
URI's query and a service file, and among `turborel::setting`'s
constants; its variable of the environment, if it has one; what it says;
and its default [CLIENT Where settings come from]. Each is taken from the
first layer that has it: the program's options or URI, the service's
section, the environment, the defaults. A variable set but empty gives
nothing.

| Setting | Variable | What it says | Default |
|---|---|---|---|
| `host` | TURBOREL_HOST | The servers, by name or address, comma-separated; each may carry its port as `name:port`, an IPv6 address as `[address]:port`; a path names a Unix socket (on Windows, a named pipe) | `localhost` |
| `port` | TURBOREL_PORT | The port of each host that carries none: one for all, or one each, comma-separated | 7422 |
| `user` | TURBOREL_USER | The user to connect as | none: it must be given |
| `database` | TURBOREL_DATABASE | The database signed in to, of those the server serves, an identifier; a URI's path names it; on a node of a cluster, a range's database `RANGE_n` *(extension)* | none: the server's default, on a node of a cluster its default range's |
| `range` | TURBOREL_RANGE | The range of a cluster the connection is for, a whole number from 1, sent as Hello's attribute `range`; a server that is no node of a cluster refuses it, SQLSTATE 08004 *(extension)* | none: no attribute |
| `role` | TURBOREL_ROLE | The role the session sets as it signs in, as SET ROLE would *(extension)* | none: the user's default role |
| `password` | TURBOREL_PASSWORD | The user's password | the password file's |
| `tls_mode` | TURBOREL_TLS_MODE | `disable`, `prefer`, `require`, `verify-ca` or `verify-full`; a Unix socket or named pipe uses no TLS whatever the mode | `verify-full` |
| `channel_binding` | | `disable`, `prefer` or `require` | `require` for SCRAM over TLS that `verify-ca` or `verify-full` verifies, else `prefer` |
| `application_name` | TURBOREL_APPLICATION_NAME | The program's name, sent as the connection attribute `application` | none |
| `connect_timeout` | TURBOREL_CONNECT_TIMEOUT | Whole seconds each step of connecting waits; 0 for no limit | 30 |
| `service` | TURBOREL_SERVICE | The section of the service file to read | none |
| `service_file` | TURBOREL_SERVICE_FILE | The service file | `~/.turborel_service.conf` |
| `passfile` | TURBOREL_PASSFILE | The password file | `~/.turborel_pass` |
| `target` | | `any`, `read-write` or `read-only` | `any` |
| `load_balance` | | `disable`, the hosts tried in order, or `random` | `disable` |
| `tls_roots` | TURBOREL_TLS_ROOTS | A PEM file of the certificate authorities trusted | none |
| `tls_system_roots` | | `true` to trust the platform's authorities too | `false` |
| `tls_certificate`, `tls_key` | | PEM files of the client's certificate chain and key, to present | none |
| `server_name` | | The name the server's certificate is checked against | the host's |
| `tls_least_version` | | `1.2` or `1.3`, the least TLS version taken | `1.3` |
| `tls_key_exchange` | | The key exchange groups offered, by commas, in order; those the platform's TLS lacks left out | `X25519MLKEM768,X25519,SECP256R1,SECP384R1` |

A service file cannot set `service` or `service_file`. A URI's path of
more than one segment is refused. `~` is the home
directory: HOME, or on Windows USERPROFILE. A setting the table has not,
a word a setting does not take, or no user, is refused, SQLCODE -919,
SQLSTATE 08001.
