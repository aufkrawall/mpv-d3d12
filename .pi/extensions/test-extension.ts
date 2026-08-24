import type { ExtensionAPI } from "@earendil-works/pi-coding-agent";

export default function (pi: ExtensionAPI) {
  pi.registerCommand("test-ext", {
    description: "Test if extensions are loading",
    handler: async (_args, ctx) => {
      ctx.ui.notify("Extension loaded successfully!", "success");
      return "Extension is working!";
    }
  });
}
