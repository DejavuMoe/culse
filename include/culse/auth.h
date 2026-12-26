#ifndef CULSE_AUTH_H
#define CULSE_AUTH_H

#include "culse/common.h"
#include "culse/config.h"
#include "culse/crypto.h"

#define CULSE_MAX_SESSIONS   32U
#define CULSE_MAX_RATELIMIT  64U
#define CULSE_SID_HEX_LEN    64U
#define CULSE_SESSION_TTL    86400LL
#define CULSE_ADMIN_USER_MAX 32U
#define CULSE_ADMIN_USER_DEFAULT "admin"

typedef struct {
    char    node_id[32];
    uint8_t token_hash[CULSE_HASH_BYTES];
} culse_node_secret_t;

typedef struct {
    bool     active;
    uint8_t  sid[32];
    uint64_t expires_at_ms;
} culse_session_t;

typedef enum {
    CULSE_RL_EMPTY  = 0,
    CULSE_RL_WINDOW = 1,
    CULSE_RL_LOCKED = 2
} culse_rl_state_t;

typedef struct {
    culse_rl_state_t state;
    char             ip[64];
    uint64_t         window_start_ms;
    uint32_t         fails;
    uint64_t         locked_until_ms;
} culse_ratelimit_t;

typedef struct {
    char                secrets_path[256];
    char                admin_user[CULSE_ADMIN_USER_MAX + 1U];
    char                admin_pw_hash[CULSE_PWHASH_MAX_LEN];
    char                admin_password[256];
    char                telegram_bot_token[128];
    char                webhook_secret[128];
    /*
     * The verification table for agents. Its home is the nodes table (one row holds a node and
     * the hash of its token); this copy is filled from there at start and kept in step with it.
     */
    size_t              node_secret_count;
    culse_node_secret_t node_secrets[CULSE_MAX_NODES];
    /*
     * True while the secrets file still carries `node_token.<id>` lines written by a hub that
     * kept them there. The hub moves them into the nodes table at start, clears this and rewrites
     * the file without them; until that has worked, culse_auth_save keeps writing them back.
     */
    bool                node_tokens_in_file;

    culse_session_t     sessions[CULSE_MAX_SESSIONS];
    culse_ratelimit_t   ratelimits[CULSE_MAX_RATELIMIT];
    /* Guesses left (x1000) for clients the full table cannot hold; see auth.c */
    int64_t             overflow_milli;
    uint64_t            overflow_at_ms;
    /* Argon2 time left (us) before verifications are refused; see auth.c */
    int64_t             kdf_budget_us;
    uint64_t            kdf_at_ms;
    /* Verifications run so far; the hub watches it to keep to one per event-loop tick */
    uint64_t            kdf_runs;

    uint32_t            argon2_mem_kib;
    uint32_t            argon2_passes;
} culse_auth_t;

void culse_auth_init(culse_auth_t *auth, const char *secrets_path);
culse_err_t culse_auth_load_or_bootstrap(culse_auth_t *auth, const char *initial_pw_opt,
                                         char *out_generated_pw, size_t gen_cap);
culse_err_t culse_auth_save(const culse_auth_t *auth);

/* Admin credentials & session management (with per-IP brute-force rate limit) */
/* 1-32 characters of [A-Za-z0-9_.-]. */
bool culse_auth_username_valid(const char *username);
culse_err_t culse_auth_set_username(culse_auth_t *auth, const char *username);
culse_err_t culse_auth_set_password(culse_auth_t *auth, const char *new_pw);
/*
 * A wrong username and a wrong password are indistinguishable: both return CULSE_ERR_AUTH, both
 * count toward the rate limit, and the Argon2 verification runs either way. CULSE_ERR_LIMIT, with
 * no verification run, while the client is locked out, while the limiter table is full and the
 * shared overflow allowance is used up, or while the global Argon2 time budget is spent.
 */
culse_err_t culse_auth_login(culse_auth_t *auth, const char *client_ip, const char *username,
                             const char *password, char out_sid[CULSE_SID_HEX_LEN + 1U]);
/*
 * Checks the admin password alone (a signed-in admin confirming a credential change). Same Argon2
 * verification and the same per-client rate limit as a login: CULSE_OK, CULSE_ERR_AUTH for a wrong
 * or missing password, CULSE_ERR_LIMIT while the client is locked out.
 */
culse_err_t culse_auth_verify_password(culse_auth_t *auth, const char *client_ip, const char *password);
bool culse_auth_verify_session(culse_auth_t *auth, const char *sid);
void culse_auth_logout(culse_auth_t *auth, const char *sid);

/* Node bearer token management (BLAKE2b-256 + constant-time verify) */
/* A fresh token: the plaintext is shown to the admin once, only its hash is ever stored. */
culse_err_t culse_auth_new_node_token(char *out_plaintext_token, size_t out_cap,
                                      uint8_t out_hash[CULSE_HASH_BYTES]);
/*
 * The three below change the verification table in memory only; the caller writes the nodes
 * table, where the hashes are kept.
 */
/* Puts a node's hash into the table (replacing the one it had). */
culse_err_t culse_auth_set_node_token(culse_auth_t *auth, const char *node_id,
                                      const uint8_t hash[CULSE_HASH_BYTES]);
/* new + set in one step. */
culse_err_t culse_auth_issue_node_token(culse_auth_t *auth, const char *node_id,
                                        char *out_plaintext_token, size_t out_cap);
culse_err_t culse_auth_revoke_node_token(culse_auth_t *auth, const char *node_id);
bool culse_auth_verify_node_token(const culse_auth_t *auth, const char *bearer_token,
                                  char *out_node_id, size_t node_id_cap);

#endif /* CULSE_AUTH_H */
