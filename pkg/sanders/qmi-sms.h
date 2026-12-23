/* Linked into the modem session. qmi-sms's own main stays the CLI. */
int sms_setup(const char *dir);
int sms_poll(int timeout_ms);
