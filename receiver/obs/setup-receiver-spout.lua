-- setup-receiver-spout.lua — static OBS Lua script for Spout Put Receive cards.
--
-- Low-trust, no-network path: runs entirely inside OBS and opens no socket. It only checks
-- whether the known plugin DLL paths exist (io.open, no data is read), and writes nothing to
-- disk. Creates/reuses one dedicated scene and upserts one "spout_capture" source per sender
-- name pasted in. It never switches the active scene, never deletes anything, and never
-- repositions sources you have already placed.
--
-- Requirements: the obs-spout2-plugin (win-spout) must be installed in OBS. Unlike the legacy
-- browser-source script, obs-shaderfilter is NOT required because Spout carries alpha natively.
--
-- How to use:
--   1. OBS -> Tools -> Scripts -> "+" -> select this file.
--   2. In Spout Put, click "Copy Spout names for Lua" (Receive tab or Settings tab) and paste
--      into the "Receiver Spout sender names" box below (one exact name per line).
--   3. Press "Create / update Spout sources".
--   4. Re-run whenever a card's Spout name changes: existing "Spout Put Receiver 1..N" sources
--      have their sender pin updated in place while keeping your layout, crops, and filters.
--      Source numbers follow the order of the pasted list (blank and # comment lines skipped),
--      not the receive card slot; keep the list in card order, and re-paste if you add or
--      remove a card above an existing one.

local obs = obslua or obs
if obs == nil then
    obs = {}
end

local SCRIPT_BUILD = "2026-12-06b"
local SPOUT_SOURCE_ID = "spout_capture"
local SPOUT_PLUGIN_MODULE = "win-spout"
local SPOUT_PLUGIN_PAGE = "https://github.com/Off-World-Live/obs-spout2-plugin/releases"

-- Strictly rejected during validation: OBS's Spout2 plugin uses "usefirstavailablesender" as its
-- fallback-to-any-sender sentinel. Writing it would break the scene if OBS starts before the
-- receiver is live (every source would latch onto whatever other Spout sender is running).
-- Every source created/updated by this script is hardcoded to its exact sender name with no fallback.
local DISALLOWED_FALLBACK_SENDER = "usefirstavailablesender"

local DEFAULT_SCENE = "Spout Put Receiver"
local DEFAULT_PREFIX = "Spout Put Receiver"
local MAX_SENDER_BYTES = 255
local MAX_SENDERS = 16

local SPOUT_PLUGIN_DLLS = {
    "%ProgramFiles%\\obs-studio\\obs-plugins\\64bit\\win-spout.dll",
    "%ProgramFiles(x86)%\\obs-studio\\obs-plugins\\64bit\\win-spout.dll",
    "%ProgramData%\\obs-studio\\plugins\\win-spout\\bin\\64bit\\win-spout.dll",
    "%APPDATA%\\obs-studio\\plugins\\win-spout\\bin\\64bit\\win-spout.dll",
}

-- OBS_BOUNDS_SCALE_INNER. Kept numeric because the SWIG binding does not reliably expose
-- the enum constant across OBS builds.
local BOUNDS_SCALE_INNER = 2

local scene_name = DEFAULT_SCENE
local input_prefix = DEFAULT_PREFIX
local sender_text = ""

-- ------------------------------------------------------------------- utilities --

local function log_info(message)
    if type(obs.script_log) == "function" then
        obs.script_log(obs.LOG_INFO, message)
    end
end

local function log_warn(message)
    if type(obs.script_log) == "function" then
        obs.script_log(obs.LOG_WARNING, message)
    end
end

local function expand(path)
    return (path:gsub("%%([%w%(%)]+)%%", function(name)
        return os.getenv(name) or ""
    end))
end

local function file_exists(path)
    if path == nil or path == "" then return false end
    local f = io.open(expand(path), "rb")
    if f == nil then return false end
    f:close()
    return true
end

local function trim(text)
    return (tostring(text or ""):match("^%s*(.-)%s*$"))
end

local function has_control_chars(text)
    return text:find("[%z\1-\31\127]") ~= nil
end

local function sanitize_label(text, fallback)
    local cleaned = trim(text):gsub("[%z\1-\31\127]", "")
    if cleaned == "" then
        return fallback
    end
    if #cleaned > MAX_SENDER_BYTES then
        return cleaned:sub(1, MAX_SENDER_BYTES)
    end
    return cleaned
end

-- ------------------------------------------------------- Spout plugin detection --

-- Mirrors setup-spout-put.lua's verified OBS module/type checks: obs_source_create() alone
-- cannot be trusted because some OBS builds return truthy userdata even for unknown source IDs.
local function spout_dll_found()
    for _, candidate in ipairs(SPOUT_PLUGIN_DLLS) do
        if file_exists(candidate) then return expand(candidate) end
    end
    return nil
end

local function module_loaded(dll_name)
    if obs.obs_get_module == nil then return nil end
    return obs.obs_get_module(dll_name) ~= nil
end

local function module_disabled(dll_name)
    if obs.obs_get_disabled_module == nil then return false end
    return obs.obs_get_disabled_module(dll_name) ~= nil
end

local function source_type_registered(id)
    if obs.obs_source_get_display_name == nil then return nil end
    local ok, name = pcall(obs.obs_source_get_display_name, id)
    if not ok then return false end
    return type(name) == "string" and name ~= ""
end

-- Returns "ready" | "disabled" | "present" | "missing".
local function spout_plugin_state()
    local registered = source_type_registered(SPOUT_SOURCE_ID)
    if registered == true then return "ready" end
    if module_disabled(SPOUT_PLUGIN_MODULE) then return "disabled" end
    if module_loaded(SPOUT_PLUGIN_MODULE) then
        if registered == nil then return "ready" end
        return "present"
    end
    if spout_dll_found() ~= nil then return "present" end
    return "missing"
end

local function spout_plugin_warning_text(state)
    if state == "ready" then return nil end
    if state == "disabled" then
        return "obs-spout2-plugin (win-spout) is disabled in OBS. Enable it, then restart OBS."
    end
    if state == "present" then
        return "obs-spout2-plugin (win-spout) is installed but unusable in this OBS. Reinstall or update it, then restart OBS."
    end
    return "obs-spout2-plugin (win-spout) is not installed. Install it, then restart OBS."
end

local function log_spout_plugin_state()
    local state = spout_plugin_state()
    if state == "ready" then
        local dll = spout_dll_found()
        log_info("obs-spout2-plugin is loaded; spout_capture sources are available" ..
                 (dll ~= nil and (" (plugin at " .. dll .. ")") or "."))
    else
        log_warn(spout_plugin_warning_text(state))
        if state ~= "disabled" then
            log_info("obs-spout2-plugin download page: " .. SPOUT_PLUGIN_PAGE)
        end
    end
    return state
end

-- ---------------------------------------------------------- sender validation --

-- Validates a single Spout sender name against Spout2 limits and rejects fallback sentinels.
-- Returns (cleaned_name, nil) on success, or (nil, reason) on failure.
local function validate_sender_name(raw)
    local name = trim(raw)
    if name == "" then
        return nil, "empty sender name"
    end
    if has_control_chars(name) then
        return nil, "contains control characters"
    end
    if #name > MAX_SENDER_BYTES then
        return nil, string.format("exceeds %d bytes (%d bytes)", MAX_SENDER_BYTES, #name)
    end
    if name:lower() == DISALLOWED_FALLBACK_SENDER then
        return nil, "refusing fallback 'usefirstavailablesender'; provide an exact sender name"
    end
    return name, nil
end

-- Parses multiline pasted text into validated, deduplicated sender names and warning strings.
local function parse_sender_lines(text)
    local names = {}
    local seen = {}
    local warnings = {}
    local line_num = 0

    for raw_line in (tostring(text or "") .. "\n"):gmatch("(.-)\r?\n") do
        line_num = line_num + 1
        local trimmed = trim(raw_line)
        if trimmed ~= "" and trimmed:sub(1, 1) ~= "#" then
            local valid, err = validate_sender_name(trimmed)
            if valid == nil then
                warnings[#warnings + 1] = string.format("Line %d skipped (%s).", line_num, err)
            elseif seen[valid] then
                warnings[#warnings + 1] = string.format("Line %d skipped (duplicate sender '%s').", line_num, valid)
            elseif #names >= MAX_SENDERS then
                warnings[#warnings + 1] = string.format("Line %d skipped (maximum %d senders reached).", line_num, MAX_SENDERS)
            else
                seen[valid] = true
                names[#names + 1] = valid
            end
        end
    end

    return names, warnings
end

-- ------------------------------------------------------------ scene/source ops --

-- A scene source reports the canvas size; nil means "do not guess".
local function canvas_size(scene)
    if type(obs.obs_source_get_width) ~= "function" then return nil end
    local width, height = nil, nil
    pcall(function()
        local scene_source = obs.obs_scene_get_source(scene)
        width = obs.obs_source_get_width(scene_source)
        height = obs.obs_source_get_height(scene_source)
    end)
    if width == nil or height == nil or width < 1 or height < 1 then
        return nil
    end
    return width, height
end

local function fit_and_stack(item, canvas_w, canvas_h)
    if item == nil or canvas_w == nil or canvas_h == nil then
        return false
    end
    local ok = pcall(function()
        local bounds = obs.vec2()
        bounds.x = canvas_w
        bounds.y = canvas_h
        obs.obs_sceneitem_set_bounds_type(item, BOUNDS_SCALE_INNER)
        obs.obs_sceneitem_set_bounds(item, bounds)
        obs.obs_sceneitem_set_bounds_alignment(item, 0) -- centre the fitted content
        local position = obs.vec2()
        position.x = 0
        position.y = 0
        obs.obs_sceneitem_set_pos(item, position)
    end)
    return ok
end

-- Creates the source or rewrites its exact spoutsenders pin (never a fallback), then ensures
-- it is in our scene. Only fits/positions newly added items so re-runs preserve layout.
local function upsert_source(scene, input_name, sender)
    local source = obs.obs_get_source_by_name(input_name)
    local state = nil

    if source ~= nil then
        local kind = obs.obs_source_get_id(source)
        if kind ~= SPOUT_SOURCE_ID then
            obs.obs_source_release(source)
            return nil, string.format("'%s' already exists as '%s' (not a Spout source)", input_name, tostring(kind))
        end
        local settings = obs.obs_source_get_settings(source)
        obs.obs_data_set_string(settings, "spoutsenders", sender)
        obs.obs_source_update(source, settings)
        obs.obs_data_release(settings)
        state = "updated"
    else
        local settings = obs.obs_data_create()
        obs.obs_data_set_string(settings, "spoutsenders", sender)
        obs.obs_data_set_int(settings, "tickspeedlimit", 1000) -- slow (1000 ms poll interval)
        obs.obs_data_set_int(settings, "compositemode", 3)
        source = obs.obs_source_create(SPOUT_SOURCE_ID, input_name, settings, nil)
        obs.obs_data_release(settings)
        if source == nil then
            return nil, string.format(
                "OBS could not create Spout source '%s' (is obs-spout2-plugin installed and OBS not in safe mode?)",
                input_name)
        end
        state = "created"
    end

    local item = obs.obs_scene_find_source(scene, input_name)
    local newly_added = false
    if item == nil then
        item = obs.obs_scene_add(scene, source)
        if item == nil then
            obs.obs_source_release(source)
            return nil, string.format("OBS could not add '%s' to the scene", input_name)
        end
        state = state .. "+added"
        newly_added = true
    end

    local fit_note = " (existing layout preserved)"
    if newly_added then
        local canvas_w, canvas_h = canvas_size(scene)
        local fitted = fit_and_stack(item, canvas_w, canvas_h)
        fit_note = fitted and " (fitted to canvas)" or " (fit to canvas failed; use Ctrl+F)"
    end

    obs.obs_source_release(source)
    return state, fit_note
end

local function on_create(properties, property)
    local plugin_state = log_spout_plugin_state()
    if plugin_state ~= "ready" then
        return false
    end

    local scene = sanitize_label(scene_name, DEFAULT_SCENE)
    local prefix = sanitize_label(input_prefix, DEFAULT_PREFIX)

    local senders, parse_warnings = parse_sender_lines(sender_text)
    for _, warn in ipairs(parse_warnings) do
        log_warn(warn)
    end
    if #senders == 0 then
        log_warn("Paste at least one valid receiver Spout sender name (one per line), then press the button again.")
        return false
    end

    -- obs_get_scene_by_name() only finds scene sources, so a non-scene source with the same
    -- name would otherwise make obs_scene_create() create a second, duplicate-named source.
    local existing = obs.obs_get_source_by_name(scene)
    if existing ~= nil then
        local is_scene = obs.obs_scene_from_source(existing)
        obs.obs_source_release(existing)
        if is_scene == nil then
            log_warn("Something in OBS is already called '" .. scene .. "' but it is not a scene, so nothing was created. Rename or remove it and run this again.")
            return false
        end
    end

    local scene_ref = obs.obs_get_scene_by_name(scene)
    if scene_ref == nil then
        scene_ref = obs.obs_scene_create(scene)
        if scene_ref == nil then
            log_warn("OBS refused to create the scene '" .. scene .. "'.")
            return false
        end
    end

    local created, updated, added, failed = 0, 0, 0, {}
    for index, sender in ipairs(senders) do
        local input_name = prefix .. " " .. index
        local state, detail = upsert_source(scene_ref, input_name, sender)
        if state == nil then
            failed[#failed + 1] = detail
        else
            if state:find("created", 1, true) then created = created + 1 end
            if state:find("updated", 1, true) then updated = updated + 1 end
            if state:find("added", 1, true) then added = added + 1 end
            log_info(string.format("%s: '%s' pinned to '%s'%s", state, input_name, sender, detail))
        end
    end

    obs.obs_scene_release(scene_ref)

    log_info(string.format(
        "Scene '%s': %d created, %d updated, %d scene items added. Nothing else was changed.",
        scene, created, updated, added))
    for _, reason in ipairs(failed) do
        log_warn(reason)
    end
    return false
end

-- ------------------------------------------------------------------ script API --

function script_description()
    return "Adds Spout Put receiver sources to a dedicated OBS scene with zero network access. " ..
           "Requires obs-spout2-plugin (obs-shaderfilter is not needed). " ..
           "Copy the exact sender names from Spout Put (one per line), paste them below, and press the button. " ..
           "Every source is pinned to its exact sender name with no fallback. " ..
           "New sources are fitted uniformly and stacked at (0,0); re-runs update pins in place without " ..
           "moving already-placed sources, switching scenes, or deleting anything."
end

function script_defaults(settings)
    obs.obs_data_set_default_string(settings, "scene_name", DEFAULT_SCENE)
    obs.obs_data_set_default_string(settings, "input_prefix", DEFAULT_PREFIX)
    obs.obs_data_set_default_string(settings, "sendernames", "")
    obs.obs_data_set_default_string(settings, "spout_plugin_page", SPOUT_PLUGIN_PAGE)
end

function script_update(settings)
    scene_name = obs.obs_data_get_string(settings, "scene_name")
    input_prefix = obs.obs_data_get_string(settings, "input_prefix")
    sender_text = obs.obs_data_get_string(settings, "sendernames")
end

function script_load(settings)
    script_update(settings)
    pcall(function()
        log_info("setup-receiver-spout.lua " .. SCRIPT_BUILD ..
                 ": paste exact sender names, then press Create / update Spout sources. No network access.")
    end)
    pcall(function() log_spout_plugin_state() end)
end

function script_properties()
    local props = obs.obs_properties_create()

    local state = spout_plugin_state()
    if state ~= "ready" then
        local row = obs.obs_properties_add_text(props, "spout_plugin_warning",
            spout_plugin_warning_text(state), obs.OBS_TEXT_INFO)
        if row ~= nil and obs.obs_property_text_set_info_type ~= nil
                and obs.OBS_TEXT_INFO_ERROR ~= nil then
            pcall(obs.obs_property_text_set_info_type, row, obs.OBS_TEXT_INFO_ERROR)
        end
        obs.obs_properties_add_text(props, "spout_plugin_page",
            "Download page (click it, then Ctrl+A and Ctrl+C to copy)", obs.OBS_TEXT_DEFAULT)
    end

    obs.obs_properties_add_text(props, "scene_name", "OBS scene (created or reused)", obs.OBS_TEXT_DEFAULT)
    obs.obs_properties_add_text(props, "input_prefix", "Source name prefix (numbered 1,2,3...)", obs.OBS_TEXT_DEFAULT)
    obs.obs_properties_add_text(props, "sendernames",
        "Receiver Spout sender names (one per line, exact)", obs.OBS_TEXT_MULTILINE)

    local create_button = obs.obs_properties_add_button(props, "create", "Create / update Spout sources", on_create)
    if create_button ~= nil and state ~= "ready" and obs.obs_property_set_enabled ~= nil then
        pcall(obs.obs_property_set_enabled, create_button, false)
    end

    return props
end
