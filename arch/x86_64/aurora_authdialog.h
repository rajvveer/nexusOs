/* The Aurora authentication agent (aurora_authdialog.c): the password dialog for the authorization broker
 * nexus-polkitd (sec2: /usr/libexec/nexus-polkitd on /run/nexus-polkit.sock, the PolicyKit1 CheckAuthorization subset).
 *
 *   aurora-app authenticate ACTION [--app NAME] [--description TEXT] [--passfd N] [--newpass N]
 *                           [--account OPERATION ARG... | -- PROGRAM ARG...]
 *
 * QUERY uid ACTION; AUTHORIZED: done without a dialog; CHALLENGE: a modal dialog names the requesting application, what
 * it wants to do and the action id, and asks for the user's own password (auth_self / auth_admin rules); each attempt
 * is a CHECK, wrong ones are reported with the attempt count, the broker's lockout (five tries, "DENIED throttled")
 * locks the dialog with a countdown. What the broker remembers (auth_admin_keep) is for the program that started this
 * dialog. What follows a right password:
 *   -- PROGRAM ARG...      the program runs through /usr/bin/pkexec. Whatever ACTION says, the action is pkexec's, and the
 *                          dialog shows the full command line; one too long to be shown is refused.
 *   --account OPERATION    passwd USER | useradd USER FULLNAME 0|1 | userdel USER | admin USER 0|1: the account helper
 *                          (nexus_auth_user.c) does it; --newpass N is a pipe with the new password (passwd, useradd).
 *   --passfd N             the password goes to root's own service that started the dialog (nexus-logind): N has to be
 *                          that service's socketpair (SO_PEERCRED, and no name on either end, as a connection has), and
 *                          nobody else gets it.
 * Any program of the user can start this dialog, so the sentence it shows is made from the request (aurora_authtext.h);
 * the starter's NAME (shortened) and TEXT are quotes in printable ASCII - only a --passfd starter, which is root, says
 * the sentence itself - and of its environment only the way to Aurora and the language are kept.
 * Exit status: 0 authorized (or PROGRAM's status), 1 cancelled, 2 usage or no broker, 3 not allowed, 4 locked out,
 * AURORA_AUTH_HELPER_FAILED + AURORA_AUTH_*: the account helper could not do it.
 * Lines "[64] AURORA AUTH ..." go to stdout for tests (never the password). */
#ifndef AURORA_AUTHDIALOG_H
#define AURORA_AUTHDIALOG_H
#include <stdbool.h>
#include <stddef.h>

#define AURORA_POLKIT_SOCKET "/run/nexus-polkit.sock"
#define AURORA_ACTION_ACCOUNTS "org.nexus.accounts.manage"   /* add/remove accounts, administrators (auth_admin) */
#define AURORA_ACTION_EXEC "org.freedesktop.policykit.exec"     /* pkexec: run a program as root (auth_admin) */
#define AURORA_AUTH_HELPER_FAILED 10
/* One request to the broker (none is reached unless it runs as root): "AUTHORIZED", "CHALLENGE", "DENIED <reason>", or
 * "" when it cannot be reached. */
bool aurora_authz_request(const char* line, char* reply, size_t size);
bool aurora_authz_available(void);                      /* the broker answers */
bool aurora_authz_known(const char* action);             /* ACTIONS lists it */
int aurora_authdialog_main(int argc, char** argv);       /* aurora-app authenticate ...: the window id, or exits */
#endif
