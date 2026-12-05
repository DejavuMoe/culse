import { render } from "preact";
import "./styles/app.css";
import { bootTheme } from "./theme";
import { App } from "./App";

bootTheme();

const root = document.getElementById("root");
if (root) {
  render(<App />, root);
}
