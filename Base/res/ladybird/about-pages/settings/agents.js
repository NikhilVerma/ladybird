const mcpEnabled = document.querySelector("#mcp-enabled");
const mcpOptions = document.querySelector("#mcp-options");
const mcpStatus = document.querySelector("#mcp-status");
const mcpFlagNote = document.querySelector("#mcp-flag-note");
const mcpClients = document.querySelector("#mcp-clients");
const mcpSocketPath = document.querySelector("#mcp-socket-path");
const mcpControlGrants = document.querySelector("#mcp-control-grants");
const mcpControlNote = document.querySelector("#mcp-control-note");
const mcpAccessLevels = [...document.querySelectorAll('input[name="mcp-access-level"]')];
const agentsPanel = document.querySelector("#tab-agents");

// The first three grants have a message of their own. The others are rules, which are set by the key that the
// settings keep them under.
const GRANTS_WITH_OWN_MESSAGE = {
    mcpAllowNavigate: ["#mcp-allow-navigate", "setMCPAllowNavigate"],
    mcpAllowInteract: ["#mcp-allow-interact", "setMCPAllowInteract"],
    mcpAllowEvaluate: ["#mcp-allow-evaluate", "setMCPAllowEvaluate"],
};
const GRANTS_BY_RULE = {
    mcpReadContent: "#mcp-read-content",
    mcpReadScreenshots: "#mcp-read-screenshots",
    mcpReadCookies: "#mcp-read-cookies",
    mcpWriteCookies: "#mcp-write-cookies",
    mcpImportCookies: "#mcp-import-cookies",
};
const SITE_LISTS = {
    mcpBlockedSites: "blocked",
    mcpAllowedSites: "allowed",
};

const sites = { mcpBlockedSites: [], mcpAllowedSites: [] };

function setRule(key, value) {
    ladybird.sendMessage("setMCPRule", { key, value });
}

function showAccessLevel(level) {
    for (const choice of mcpAccessLevels) {
        choice.checked = choice.value === level;
    }
    const readOnly = level !== "control";
    mcpControlGrants.classList.toggle("mcp-without-effect", readOnly);
    mcpControlNote.hidden = !readOnly;
}

function showSites(key) {
    const list = document.querySelector(`#mcp-${SITE_LISTS[key]}-sites`);
    list.replaceChildren(
        ...sites[key].map(site => {
            const row = document.createElement("div");
            const name = document.createElement("span");
            name.className = "item-name";
            name.textContent = site;
            const remove = document.createElement("button");
            remove.className = "link-button";
            remove.textContent = "Remove";
            remove.setAttribute("aria-label", `Remove ${site}`);
            remove.addEventListener("click", () => {
                setRule(
                    key,
                    sites[key].filter(other => other !== site)
                );
            });
            row.append(name, remove);
            return row;
        })
    );
    list.hidden = sites[key].length === 0;
}

const loadSettings = settings => {
    if (Object.hasOwn(settings, "mcpEnabled")) {
        mcpEnabled.checked = settings.mcpEnabled === true;
        mcpOptions.classList.toggle("hidden", !mcpEnabled.checked);
        // The server starts or stops with the setting.
        ladybird.sendMessage("loadMCPStatus");
    }
    for (const [key, [selector]] of Object.entries(GRANTS_WITH_OWN_MESSAGE)) {
        if (Object.hasOwn(settings, key)) {
            document.querySelector(selector).checked = settings[key] === true;
        }
    }
    for (const [key, selector] of Object.entries(GRANTS_BY_RULE)) {
        if (Object.hasOwn(settings, key)) {
            document.querySelector(selector).checked = settings[key] === true;
        }
    }
    if (Object.hasOwn(settings, "mcpAccessLevel")) {
        showAccessLevel(settings.mcpAccessLevel);
    }
    for (const key of Object.keys(SITE_LISTS)) {
        if (Object.hasOwn(settings, key)) {
            sites[key] = Array.isArray(settings[key]) ? settings[key] : [];
            showSites(key);
        }
    }
};

const loadStatus = status => {
    const forced = status.enabledByFlag === true;
    // NB: A server that should run and cannot says why, such as another browser that holds the socket.
    mcpStatus.textContent = status.listening ? "Listening" : status.problem || "Off";
    if (forced) {
        mcpFlagNote.textContent =
            "Forced on by command-line flags; this switch has no effect until you restart without --mcp." +
            (status.grantsFromFlag
                ? " The grants come from --mcp-allow, so the grants on this page have no effect either."
                : "");
    } else if (status.grantsFromFlag) {
        mcpFlagNote.textContent =
            "The grants come from the command-line flag --mcp-allow, so the grants on this page have no effect until you restart without it.";
    }
    mcpFlagNote.hidden = !forced && !status.grantsFromFlag;
    // NB: With the server forced on, the options are of use whatever the switch says.
    mcpOptions.classList.toggle("hidden", !mcpEnabled.checked && !status.listening);

    const clients = Array.isArray(status.clients) ? status.clients : [];
    if (!status.listening) {
        mcpClients.textContent = "";
    } else if (clients.length === 0) {
        mcpClients.textContent = "No agent is connected.";
    } else {
        const count = clients.length === 1 ? "1 agent is connected" : `${clients.length} agents are connected`;
        mcpClients.textContent = `${count}: ${clients.join(", ")}`;
    }

    mcpSocketPath.textContent = status.socketPath || "none while the server is off";
    const command = status.command ?? "";
    document.querySelector("#mcp-command").value = command;
    document.querySelector("#mcp-claude-command").value = `claude mcp add ladybird -- ${command}`;
    document.querySelector("#mcp-codex-command").value = `codex mcp add ladybird -- ${command}`;
    // NB: A command with arguments is a program and its arguments in JSON.
    const [program, ...programArguments] = command.split(" ");
    const server = programArguments.length ? { command: program, args: programArguments } : { command: program };
    document.querySelector("#mcp-json").value = JSON.stringify({ mcpServers: { ladybird: server } }, null, 2);
};

mcpEnabled.addEventListener("change", () => {
    ladybird.sendMessage("setMCPEnabled", mcpEnabled.checked);
});

for (const [selector, message] of Object.values(GRANTS_WITH_OWN_MESSAGE)) {
    const grant = document.querySelector(selector);
    grant.addEventListener("change", () => ladybird.sendMessage(message, grant.checked));
}

for (const [key, selector] of Object.entries(GRANTS_BY_RULE)) {
    const grant = document.querySelector(selector);
    grant.addEventListener("change", () => setRule(key, grant.checked));
}

for (const choice of mcpAccessLevels) {
    choice.addEventListener("change", () => {
        if (choice.checked) {
            showAccessLevel(choice.value);
            setRule("mcpAccessLevel", choice.value);
        }
    });
}

for (const [key, kind] of Object.entries(SITE_LISTS)) {
    const input = document.querySelector(`#mcp-${kind}-site`);
    const add = () => {
        const site = input.value.trim();
        if (site === "") {
            return;
        }
        input.value = "";
        setRule(key, [...sites[key], site]);
    };
    document.querySelector(`#mcp-add-${kind}-site`).addEventListener("click", add);
    input.addEventListener("keydown", event => {
        if (event.key === "Enter") {
            add();
        }
    });
}

for (const button of document.querySelectorAll(".mcp-copy")) {
    button.addEventListener("click", async () => {
        const field = document.querySelector(`#${button.dataset.copies}`);
        field.select();
        try {
            await navigator.clipboard.writeText(field.value);
            button.textContent = "Copied";
        } catch {
            // The text stays selected, so the user can copy it by hand.
            button.textContent = "Selected: copy it now";
        }
        setTimeout(() => (button.textContent = "Copy"), 2000);
    });
}

document.addEventListener("WebUIMessage", event => {
    if (event.detail.name === "loadSettings") {
        loadSettings(event.detail.data);
    } else if (event.detail.name === "mcpStatus") {
        loadStatus(event.detail.data);
    }
});

// The status follows the server while the section is shown: agents come and go without a setting changing.
document.addEventListener("WebUILoaded", () => {
    ladybird.sendMessage("loadMCPStatus");
    setInterval(() => {
        if (agentsPanel.classList.contains("active")) {
            ladybird.sendMessage("loadMCPStatus");
        }
    }, 2000);
});
