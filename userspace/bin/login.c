/**-----------------------------------------------------------------------------

 @file    login.c
 @brief   Authenticate a console user and start the shell.

 **-----------------------------------------------------------------------------
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/types.h>

#include <passwd.h>

static void read_name(char *buf, size_t size)
{
    write(1, "HanOS login:", 12);
    write(1, " ", 1);
    if (fgets(buf, (int) size, stdin) != NULL) {
        char *nl = strchr(buf, '\n');

        if (nl != NULL)
            *nl = '\0';
    }
    if (buf[0] == '\0')
        snprintf(buf, size, "root");
}

static const char *pick_shell(const char *shell)
{
    if (access("/bin/bash", X_OK) == 0)
        return "/bin/bash";
    if (shell != NULL && shell[0] != '\0' && access(shell, X_OK) == 0)
        return shell;
    if (access("/data/bin/bash", X_OK) == 0)
        return "/data/bin/bash";
    return "/bin/hansh";
}

int main(void)
{
    char user[64];
    uint32_t uid = 0;
    uint32_t gid = 0;
    char shell[128] = "/bin/bash";
    char hash[256];

    read_name(user, sizeof(user));
    if (!pw_lookup(user, &uid, &gid, shell, sizeof(shell))) {
        printf("login: unknown user %s\n", user);
        return 1;
    }

    if (!pw_shadow_get(user, hash, sizeof(hash)))
        hash[0] = '\0';

    if (hash[0] == '\0' && pw_shadow_unavailable()) {
        /* The store that holds the shadow cannot be read, so authentication
         * against it would bypass the password anyway. Refuse the login and
         * let init restart it once the store is back. */
        printf("login: password store unavailable; refusing login\n");
        return 1;
    } else if (hash[0] == '\0') {
        /* First login for this user: force a password. */
        printf("Password not set for %s. Set it now.\n", user);
        char first[256];
        char second[256];

        pw_read_password("New password: ", first, sizeof(first));
        pw_read_password("Retype new password: ", second, sizeof(second));
        if (first[0] == '\0') {
            printf("login: empty password rejected\n");
            return 1;
        }
        if (strcmp(first, second) != 0) {
            printf("login: passwords do not match\n");
            return 1;
        }
        char nh[256];

        pw_hash_new(first, nh, sizeof(nh));
        if (!pw_shadow_set(user, nh))
            printf("login: cannot save the password to %s (errno %d)\n",
                   PW_SHADOW_PATH, errno);
        else
            printf("login: password set\n");
    } else {
        int tries;

        for (tries = 0; tries < 3; tries++) {
            char p[256];

            pw_read_password("Password: ", p, sizeof(p));
            if (pw_verify(hash, p))
                break;
            printf("Login incorrect\n");
        }
        if (tries == 3)
            return 1;
    }

    if (setgid(gid) != 0 || setuid(uid) != 0) {
        printf("login: cannot switch to %u:%u\n", uid, gid);
        return 1;
    }

    /* Land the session in the persistent home on /data so edits survive a
     * reboot; fall back to the inherited /root when /data is not mounted. */
    const char *home = "/root";
    char path[256];

    if (access("/data/root", F_OK) == 0 && chdir("/data/root") == 0)
        home = "/data/root";
    setenv("HOME", home, 1);
    snprintf(path, sizeof(path), "%s/.config", home);
    setenv("XDG_CONFIG_HOME", path, 1);
    snprintf(path, sizeof(path), "%s/.local/share", home);
    setenv("XDG_DATA_HOME", path, 1);
    snprintf(path, sizeof(path), "%s/.local/state", home);
    setenv("XDG_STATE_HOME", path, 1);
    snprintf(path, sizeof(path), "%s/.cache", home);
    setenv("XDG_CACHE_HOME", path, 1);
    setenv("XDG_RUNTIME_DIR", "/tmp", 1);
    snprintf(path, sizeof(path), "%s/.local/state/bash/history", home);
    setenv("HISTFILE", path, 0);

    const char *sh = pick_shell(shell);
    char *argv[2] = { (char *) sh, NULL };

    execv(sh, argv);
    printf("login: cannot exec %s\n", sh);
    return 1;
}
