# LwIP raw-API FTP server

Small, plaintext FTP server for an application using the LwIP TCP raw API. The module does not modify or patch LwIP. It uses port 21 for control, port 20 as the local source port for active data connections, and the port negotiated with `PASV` for passive data connections (as required by FTP's data connection model).

## Integration

Add `ftp_server.c` to the application build, include this directory and the LwIP include directories, and provide an `ftp_fs_ops_t` adapter for the application's filesystem. Paths passed to the adapter are absolute paths rooted at `/`. The adapter owns its file and directory handles. `open` receives `r`, `w`, or `a`; callbacks return zero on success, except `readdir`, which returns one for an entry and zero at end of directory. `read` and `write` must set their byte counts.

Call `ftp_server_start()` and `ftp_server_stop()` from the LwIP core context. Keep the filesystem adapter and its context alive until stop. With `NO_SYS=1`, keep calling `sys_check_timeouts()` from the main loop that services LwIP; the server schedules its transfer work through LwIP's timeout queue. The interval defaults to 20 ms and can be changed with `FTP_SERVER_POLL_INTERVAL_MS`. RETR and LIST processing handles at most one data chunk per timeout so SD-card reads do not run inside TCP callbacks. The adapter should perform blocking SD-card operations quickly; the raw API must not be called from an unrelated thread.

The server allows any USER/PASS pair because this implementation provides no credential validation or encryption. By default, file and directory commands are available without login. Define `FTP_LOGIN_REQUIRED` as `1` before compiling `ftp_server.c` to require a `USER` followed immediately by `PASS` first; the supplied values are still not checked. It supports USER, PASS, QUIT, NOOP, SYST, TYPE, STRU, MODE, PWD, CWD, CDUP, PORT, PASV, RETR, STOR, APPE, REST, LIST, NLST, SIZE, MKD, RMD, DELE, RNFR, RNTO, and ABOR. Session count and transfer buffers are fixed at compile time in `ftp_server.c`.

This is an embedded FTP subset, not a complete implementation of every RFC 959 command or reply. It does not provide TLS, user permissions, IPv6 `EPSV`, timestamps, or asynchronous/blocking-safe filesystem workers. Do not expose it to untrusted networks.
