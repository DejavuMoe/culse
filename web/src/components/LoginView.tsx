import { useState } from "preact/hooks";
import { ApiError } from "../api";
import { ActionButton, useAction } from "./ui";

/** The sign-in screen. It is a route of its own; failures are reported under the fields, never in a popup. */
export function LoginView({ onSignIn }: { onSignIn: (username: string, password: string) => Promise<void> }) {
  const [user, setUser] = useState("");
  const [pw, setPw] = useState("");
  const act = useAction();

  const submit = (e: Event) => {
    e.preventDefault();
    if (act.phase === "busy") return;
    if (!user.trim() || !pw) { act.fail("填写用户名和密码"); return; }
    void act.run(async () => {
      try {
        await onSignIn(user.trim(), pw);
      } catch (err) {
        if (err instanceof ApiError && (err.status === 401 || err.code === "invalid_credentials")) {
          throw new Error("用户名或密码不正确");
        }
        throw err;
      }
    });
  };

  return (
    <form class="login pane" noValidate onSubmit={submit}>
      <h1>登录</h1>
      <label class="field">
        <span class="lb">用户名</span>
        <input
          class="input"
          name="username"
          autoComplete="username"
          autoCapitalize="none"
          spellcheck={false}
          autoFocus
          value={user}
          onInput={(e) => { setUser(e.currentTarget.value); if (act.phase === "failed") act.reset(); }}
        />
      </label>
      <label class="field">
        <span class="lb">密码</span>
        <input
          class="input"
          name="password"
          type="password"
          autoComplete="current-password"
          value={pw}
          onInput={(e) => { setPw(e.currentTarget.value); if (act.phase === "failed") act.reset(); }}
        />
      </label>
      <p class="login-e" role="alert">{act.phase === "failed" ? act.message : ""}</p>
      <ActionButton action={act} type="submit" class="btn primary lg" done="已登录">登录</ActionButton>
    </form>
  );
}
