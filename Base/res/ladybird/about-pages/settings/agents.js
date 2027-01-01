const mcpEnabled = document.querySelector("#mcp-enabled");
const mcpOptions = document.querySelector("#mcp-options");
const mcpCommand = document.querySelector("#mcp-command");
const mcpAllowNavigate = document.querySelector("#mcp-allow-navigate");
const mcpAllowInteract = document.querySelector("#mcp-allow-interact");
const mcpAllowEvaluate = document.querySelector("#mcp-allow-evaluate");

const loadSettings = settings => {
    if (Object.hasOwn(settings, "mcpEnabled")) {
        mcpEnabled.checked = settings.mcpEnabled === true;
        mcpOptions.classList.toggle("hidden", !mcpEnabled.checked);
    }
    if (Object.hasOwn(settings, "mcpAllowNavigate")) {
        mcpAllowNavigate.checked = settings.mcpAllowNavigate === true;
    }
    if (Object.hasOwn(settings, "mcpAllowInteract")) {
        mcpAllowInteract.checked = settings.mcpAllowInteract === true;
    }
    if (Object.hasOwn(settings, "mcpAllowEvaluate")) {
        mcpAllowEvaluate.checked = settings.mcpAllowEvaluate === true;
    }
    if (Object.hasOwn(settings, "mcp_command")) {
        mcpCommand.value = settings.mcp_command;
    }
};

mcpEnabled.addEventListener("change", () => {
    ladybird.sendMessage("setMCPEnabled", mcpEnabled.checked);
});

mcpAllowNavigate.addEventListener("change", () => {
    ladybird.sendMessage("setMCPAllowNavigate", mcpAllowNavigate.checked);
});

mcpAllowInteract.addEventListener("change", () => {
    ladybird.sendMessage("setMCPAllowInteract", mcpAllowInteract.checked);
});

mcpAllowEvaluate.addEventListener("change", () => {
    ladybird.sendMessage("setMCPAllowEvaluate", mcpAllowEvaluate.checked);
});

document.addEventListener("WebUIMessage", event => {
    if (event.detail.name === "loadSettings") {
        loadSettings(event.detail.data);
    }
});
