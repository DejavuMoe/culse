import { render } from "preact";
import "./styles/app.css";
import { bootTheme } from "./theme";
import { bootLang } from "./i18n";
import { App } from "./App";

bootTheme();
bootLang();

const root = document.getElementById("root");
if (root) {
  render(<App />, root);
}
