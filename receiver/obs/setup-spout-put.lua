-- setup-spout-put.lua — build the "Spout-Put" scene used for real-world testing
--
-- PURPOSE: real-world testing. Somebody else's Game Capture is streaming their
-- avatar to you over VDO.Ninja, and this puts that stream into your OBS so you can
-- watch it as they see it. It creates two browser sources named `<name>1080` and
-- `<name>720` in a scene called "Spout-Put", each carrying the SBS unpack shader and
-- cropped to the picture half.
--
-- THIS IS NOT THE LATENCY-MEASUREMENT SCRIPT. The latency/testing scene is built by
-- setup-test-scene.lua beside this one, which also offers a local Spout source for
-- side-by-side comparison. Do not measure anything in the scene this creates: the
-- probe rejects a scaled pattern block by design, and this script deliberately scales
-- and centres its sources to fill the canvas.
--
-- How to run it: OBS > Tools > Scripts > "+" > pick this file, then paste the
-- VDO.Ninja viewer URL, type an input name, and press the button.
--
-- What it does, and what it will not do:
--   * The "Spout-Put" scene is REUSED if it already exists, so several people's
--     inputs can live in one scene. It is created only when absent.
--   * A source whose name already exists is LEFT COMPLETELY ALONE - no duplicate, no
--     rename, no settings or URL change - and the run says so. That is what makes
--     re-running the script safe. To replace a source, delete it in OBS first.
--   * The two sources are the two wire sizes a packed sender can produce:
--       3840x1080 packed = a 1920x1080 sender's colour + mask halves
--       2560x720  packed = a 1280x720  sender's colour + mask halves
--     Only one matches the sender you are watching. The 1080 one is shown and the
--     720 one is created hidden; unhide it if your sender is the 720p configuration.
--   * Nothing else in OBS is touched: no existing scene, source or filter is modified.
--
-- Requirements: the obs-shaderfilter plugin (by Exeldro) provides the "User-defined
-- shader" filter the unpack shader needs. Without it the sources still show the
-- picture - the left half is colour - but transparency will not work.
--
-- The helper functions below are shared with setup-test-scene.lua. OBS loads scripts
-- standalone and cannot import a sibling file, so the proven ones are duplicated
-- deliberately rather than re-derived; keep the two in step if either is corrected.
-- The real-run corrections recorded in that file (never call obs_enum_filter_types,
-- the shader path resolution, the crop/fit arithmetic) apply here unchanged.

BROWSER_ID          = "browser_source"
SCENE_NAME          = "Spout-Put"
SHADER_FILTER_ID    = "shader_filter"
-- The plugin module that provides the filter above. obs_get_module() takes the DLL
-- basename with no extension, which is this string.
SHADER_FILTER_MODULE = "obs-shaderfilter"
SHADER_FILTER_NAME  = "SBS Alpha Unpack"
SHADER_FILE_NAME    = "sbs-alpha-unpack.shader"

-- The official OBS resource page for the shader filter plugin: the user can see who
-- they are being pointed at, and it is not a repository either of us controls.
SHADER_FILTER_PAGE  = "https://obsproject.com/forum/resources/obs-shaderfilter.1736/"

local SHADER_FILTER_DLLS = {
    "%ProgramFiles%\\obs-studio\\obs-plugins\\64bit\\obs-shaderfilter.dll",
    "%ProgramFiles(x86)%\\obs-studio\\obs-plugins\\64bit\\obs-shaderfilter.dll",
    "%ProgramData%\\obs-studio\\plugins\\obs-shaderfilter\\bin\\64bit\\obs-shaderfilter.dll",
    "%APPDATA%\\obs-studio\\plugins\\obs-shaderfilter\\bin\\64bit\\obs-shaderfilter.dll",
}

-- The binding name is not stable across OBS builds: some populate `obs`, some only
-- the legacy `obslua`, and the name that is absent is nil. Resolving it once into a
-- file-local means every function below has a usable binding regardless, and nothing
-- is written into the global table. Observed on OBS 32.2.2: `obs` was nil at load
-- while `obslua` held the API, so a bare `obs.` call failed with "attempt to index
-- global 'obs' (a nil value)".
local obs = obslua or obs
-- Stated in the log on load, so "is OBS running the copy I think it is" is answerable
-- from the log alone. Bump this whenever the script changes.
SCRIPT_BUILD = "2026-10-21g"
if obs == nil then
    -- Loaded outside OBS. There is no logging to report this through, and the
    -- callbacks will not run either; leaving obs nil just makes the failure obvious.
    obs = {}
end

-- ---------------------------------------------------------------- script state --

local viewer_url = ""
local input_name = ""
local shader_path = ""

-- ------------------------------------------------------------------- utilities --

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

local function log_info(msg) obs.script_log(obs.LOG_INFO, msg) end
local function log_warn(msg) obs.script_log(obs.LOG_WARNING, msg) end

-- Advisory only: a missing DLL is not proof the filter is unavailable (it can be
-- installed per-user or disabled), so this explains a failure and never concludes one.
local function shader_filter_dll_found()
    for _, candidate in ipairs(SHADER_FILTER_DLLS) do
        if file_exists(candidate) then return expand(candidate) end
    end
    return nil
end

-- OBS tells scripts both whether a plugin module loaded and whether a source/filter type
-- is registered. Verified from Lua in OBS 32.2.2:
--   obs_get_module("obs-shaderfilter")           -> userdata when loaded, nil when not
--   obs_get_disabled_module("obs-shaderfilter")  -> userdata when disabled, nil otherwise
--   obs_source_get_display_name("shader_filter") -> "User-defined shader" when the type
--                                                   exists, nil when it does not
-- The module name is the DLL basename with no extension: "obs-shaderfilter.dll" returns
-- nil. obs_source_create() must NOT be used as the test: on this build it returns a
-- truthy userdata even when it logs "Source ID ... not found" and "Failed to create
-- source", so a nil check never fires. An earlier version of this file trusted that
-- check and reported the plugin as loaded with its DLL renamed.
local function module_loaded(dll_name)
    if obs.obs_get_module == nil then return nil end
    return obs.obs_get_module(dll_name) ~= nil
end

local function module_disabled(dll_name)
    if obs.obs_get_disabled_module == nil then return false end
    return obs.obs_get_disabled_module(dll_name) ~= nil
end

-- true / false, or nil when the binding is missing on this OBS build.
local function filter_type_registered(id)
    if obs.obs_source_get_display_name == nil then return nil end
    local ok, name = pcall(obs.obs_source_get_display_name, id)
    if not ok then return false end
    return type(name) == "string" and name ~= ""
end

-- "ready" | "disabled" | "present" | "missing".
local function shader_filter_state()
    local registered = filter_type_registered(SHADER_FILTER_ID)
    if registered == true then return "ready" end
    if module_disabled(SHADER_FILTER_MODULE) then return "disabled" end
    if module_loaded(SHADER_FILTER_MODULE) then
        -- A loaded module normally means the type is usable; only an explicit "false"
        -- from the type query justifies calling it present-but-unusable.
        if registered == nil then return "ready" end
        return "present"
    end
    if shader_filter_dll_found() ~= nil then return "present" end
    return "missing"
end

-- Plain language, one action each. An inexperienced user reads these as instructions, not
-- diagnostics: say what is wrong and what to do about it, and stop there. Kept short on
-- purpose - OBS renders info text in the narrow value column, so every extra line wraps.
local function shader_filter_warning_text(state)
    if state == "ready" then return nil end
    if state == "disabled" then
        return "obs-shaderfilter is disabled in OBS. Enable it, then restart OBS."
    end
    if state == "present" then
        return "obs-shaderfilter is installed but unusable in this OBS. Reinstall or update " ..
               "it, then restart OBS."
    end
    return "obs-shaderfilter is not installed. Install it, then restart OBS."
end

-- One line per call, at load, at create time, and whenever the Scripts panel is opened.
-- The URL is a separate line so the warning itself stays readable in the Scripts panel.
local function log_shader_filter_state()
    local state = shader_filter_state()
    if state == "ready" then
        local dll = shader_filter_dll_found()
        log_info("obs-shaderfilter is loaded; the unpack shader can be applied" ..
                 (dll ~= nil and (" (plugin at " .. dll .. ")") or "."))
    else
        log_warn(shader_filter_warning_text(state))
        if state ~= "disabled" then
            log_info("obs-shaderfilter download page: " .. SHADER_FILTER_PAGE)
        end
    end
    return state
end

local function join_path(dir, leaf)
    return dir:gsub("[/\\]+$", "") .. "/" .. leaf
end

-- Script first, then its parent, then a flat sibling path. script_path() returns
-- forward slashes on Windows, hence join_path rather than string concatenation.
local function resolve_shader_path()
    if shader_path ~= "" then return shader_path end
    local dir = script_path()
    if dir == nil then return nil end
    dir = dir:gsub("[/\\]+$", "")
    local candidates = {
        join_path(dir, SHADER_FILE_NAME),
        join_path(dir:gsub("[/\\][^/\\]*$", ""), SHADER_FILE_NAME),
        dir .. "\\" .. SHADER_FILE_NAME,
    }
    for _, candidate in ipairs(candidates) do
        if file_exists(candidate) then
            shader_path = candidate
            return candidate
        end
    end
    return nil
end

local function source_exists(name)
    local source = obs.obs_get_source_by_name(name)
    if source == nil then return false end
    obs.obs_source_release(source)
    return true
end

-- ------------------------------------------------------------------ scene work --

-- VDO.Ninja now shows a spinner page to a viewer whose stream is not live, which
-- makes a normally transparent OBS source opaque on refresh. cleanoutput keeps
-- it transparent. Current Spout Put share links already carry it; normalising
-- here also covers a link pasted from an older build.
local function with_clean_output(url)
    if url:find("cleanoutput", 1, true) ~= nil then return url end
    return url .. (url:find("?", 1, true) and "&" or "?") .. "cleanoutput"
end

local function browser_settings(url, width, height)
    local s = obs.obs_data_create()
    obs.obs_data_set_string(s, "url", with_clean_output(url))
    obs.obs_data_set_int(s, "width", width)
    obs.obs_data_set_int(s, "height", height)
    -- Deliberate: OBS's own defaults are 30 fps and shutdown off. A 30 Hz browser
    -- source shows a 60 Hz sender at half its update rate, and leaving shutdown off
    -- makes the source register as a peer to any Game Capture still using the same
    -- room/stream/password, which pollutes the sender's own readings.
    obs.obs_data_set_int(s, "fps", 60)
    obs.obs_data_set_bool(s, "fps_custom", true)
    obs.obs_data_set_bool(s, "shutdown", true)
    return s
end

local function add_browser(scene, name, url, packed_w, packed_h, crop_w)
    local settings = browser_settings(url, packed_w, packed_h)
    local source = obs.obs_source_create(BROWSER_ID, name, settings, nil)
    obs.obs_data_release(settings)
    if source == nil then
        log_warn("Could not create the browser source '" .. name .. "'.")
        return nil, nil
    end
    local item = obs.obs_scene_add(scene, source)
    -- The scene holds its own reference from obs_scene_add; releasing ours keeps one
    -- owner. The pointer stays valid for apply_shader() afterwards.
    --
    -- Crop to the picture half: the shader puts the picture in the left half of its
    -- output, so the right (mask) half is cropped away here.
    local crop = obs.obs_sceneitem_crop()
    crop.left, crop.top, crop.right, crop.bottom = 0, 0, packed_w - crop_w, 0
    obs.obs_sceneitem_set_crop(item, crop)
    obs.obs_source_release(source)
    return source, item
end

local function canvas_size(scene)
    if type(obs.obs_source_get_width) ~= "function" then return nil end
    local w, h = nil, nil
    pcall(function()
        local scene_source = obs.obs_scene_get_source(scene)
        w = obs.obs_source_get_width(scene_source)
        h = obs.obs_source_get_height(scene_source)
    end)
    if w == nil or h == nil or w < 1 or h < 1 then return nil end
    return w, h
end

-- Fit by whichever axis needs it and centre, so the content fills a matching canvas
-- exactly and an odd aspect leaves bars rather than being cropped. Positions are
-- computed because the canvas varies (1920x1080 is common; 2560x1440 exists).
local function fit_item_to_canvas(item, content_w, content_h, canvas_w, canvas_h, label)
    if item == nil or content_w == nil or content_h == nil or content_w < 1 or content_h < 1 then
        return false
    end
    local scale = math.min(canvas_w / content_w, canvas_h / content_h)
    local ok = pcall(function()
        local s = obs.vec2(); s.x = scale; s.y = scale
        obs.obs_sceneitem_set_scale(item, s)
        local p = obs.vec2()
        p.x = math.floor((canvas_w - content_w * scale) / 2)
        p.y = math.floor((canvas_h - content_h * scale) / 2)
        obs.obs_sceneitem_set_pos(item, p)
    end)
    if ok then
        log_info(string.format("Fitted '%s' to the %dx%d canvas at scale %.3f",
                               label, canvas_w, canvas_h, scale))
    else
        log_warn("Could not fit '" .. label .. "' to the canvas; press Ctrl+F in OBS to do " ..
                 "the same thing by hand.")
    end
    return ok
end

-- Attach and configure the unpack shader. A nil filter source is the honest answer to
-- "is the plugin available"; obs_source_filter_add takes a filter SOURCE, not an id.
local function apply_shader(source, shader_file)
    -- Refuse before creating anything when the type is not there. On this build a failed
    -- obs_source_create() still returns a truthy userdata (and OBS logs "Failed to create
    -- source"), so creating first and checking for nil cannot tell failure from success.
    local state = shader_filter_state()
    if state ~= "ready" then
        log_warn(shader_filter_warning_text(state))
        return false
    end

    local settings = obs.obs_data_create()
    obs.obs_data_set_bool(settings, "from_file", true)
    obs.obs_data_set_string(settings, "shader_file_name", shader_file)
    obs.obs_data_set_bool(settings, "override_entire_effect", false)
    -- Contract with the publisher's packer: the mask half is BT.601 limited-range luma,
    -- the colour half is straight (unassociated) alpha.
    obs.obs_data_set_bool(settings, "limited_range", true)
    obs.obs_data_set_bool(settings, "unmultiply", false)
    obs.obs_data_set_bool(settings, "blank_right_half", true)
    obs.obs_data_set_double(settings, "split_point", 0.5)
    obs.obs_data_set_double(settings, "alpha_gain", 1.0)
    -- Script-side default of 0.5: a half lift counteracts the small vibrancy loss the
    -- encode/pack/unpack round trip introduces, without pinning the matte opaque. The
    -- shader's own default stays 0.0, so a filter added by hand still starts there.
    obs.obs_data_set_double(settings, "alpha_lift", 0.5)
    obs.obs_data_set_int(settings, "debug_view", 0)

    local filter = obs.obs_source_create(SHADER_FILTER_ID, SHADER_FILTER_NAME, settings, nil)
    obs.obs_data_release(settings)
    if filter == nil then
        log_warn(shader_filter_warning_text(shader_filter_state()))
        log_warn("The source shows the packed frame (left half is colour), with no transparency.")
        return false
    end

    local ok = pcall(function() obs.obs_source_filter_add(source, filter) end)
    obs.obs_source_release(filter)
    if not ok then
        log_warn("The shader filter was created but OBS would not attach it to the browser " ..
                 "source. Attach it by hand: right-click the source > Filters > + > " ..
                 "User-defined shader, then set the shader file to " .. shader_file)
        return false
    end
    return true
end

-- ------------------------------------------------------------------- callbacks --

local function on_create(_, _)
    if viewer_url == "" or viewer_url:find("vdo.ninja", 1, true) == nil then
        log_warn("Paste the VDO.Ninja viewer URL from Game Capture first. It looks like " ..
                 "https://vdo.ninja/?view=...&room=...&password=...")
        return false
    end
    if input_name == "" then
        log_warn("Type an input name first. The sources are named <name>1080 and <name>720, " ..
                 "so use whatever identifies this person to you - for example 'Warudo'.")
        return false
    end
    -- Trim: a stray trailing space would otherwise become part of the source name
    -- ("Warudo 1080"), which is hard to spot and makes a later re-run miss the match.
    local name_base = input_name:gsub("^%s+", ""):gsub("%s+$", "")
    if name_base == "" then
        log_warn("The input name is only whitespace. Type a name for the sources.")
        return false
    end

    local shader_file = resolve_shader_path()
    if shader_file == nil then
        log_warn("Could not find " .. SHADER_FILE_NAME .. " next to this script, so the unpack " ..
                 "shader cannot be applied. Put the shader file in the same folder as " ..
                 "setup-spout-put.lua and try again.")
        return false
    end

    -- Read-only state query; warns with the specific fix instead of continuing silently.
    -- Nothing here refuses to run: a missing plugin degrades (the packed frame stays
    -- visible) and the summary at the end reports how many sources actually got the
    -- shader.
    log_shader_filter_state()

    -- Reuse the scene when it is already there, so several inputs can share "Spout-Put".
    -- The scene pointer belongs to the source, so the source reference is held for the
    -- whole function and released at the end, whichever path was taken.
    local scene_source = nil
    local scene = nil
    local created_scene = false
    if source_exists(SCENE_NAME) then
        scene_source = obs.obs_get_source_by_name(SCENE_NAME)
        if scene_source ~= nil then
            scene = obs.obs_scene_from_source(scene_source)
        end
        if scene == nil then
            log_warn("Something in OBS is already called '" .. SCENE_NAME .. "' but it is not a " ..
                     "scene, so nothing was created. Rename or remove it and run this again.")
            if scene_source ~= nil then obs.obs_source_release(scene_source) end
            return false
        end
        log_info("Adding to the existing '" .. SCENE_NAME .. "' scene. Nothing already in it is " ..
                 "modified.")
    else
        scene = obs.obs_scene_create(SCENE_NAME)
        if scene == nil then
            log_warn("OBS refused to create the scene '" .. SCENE_NAME .. "'.")
            return false
        end
        created_scene = true
    end

    local canvas_w, canvas_h = canvas_size(scene)
    if canvas_w == nil then
        log_warn("Could not read this canvas from Lua, so the sources are left at their native " ..
                 "size. Press Ctrl+F on each one in OBS to fill the canvas.")
    end

    -- The two wire sizes a packed sender can produce. Content after the crop is the
    -- picture half: 1920x1080 and 1280x720 respectively.
    local variants = {
        { suffix = "1080", packed_w = 3840, packed_h = 1080, crop_w = 1920,
          content_w = 1920, content_h = 1080, visible = true },
        { suffix = "720",  packed_w = 2560, packed_h = 720,  crop_w = 1280,
          content_w = 1280, content_h = 720,  visible = false },
    }

    local created, skipped, shader_applied, fitted = 0, 0, 0, 0
    for _, variant in ipairs(variants) do
        local name = name_base .. variant.suffix
        if source_exists(name) then
            -- Deliberately untouched: this is what makes a re-run safe. Replacing a
            -- source means deleting it in OBS first, which is also the only way to
            -- change its URL.
            skipped = skipped + 1
            log_info("'" .. name .. "' already exists, so it was left exactly as it is. Delete " ..
                     "it in OBS first if you want this script to build it again.")
        else
            local source, item = add_browser(scene, name, viewer_url, variant.packed_w,
                                             variant.packed_h, variant.crop_w)
            if source ~= nil then
                created = created + 1
                if apply_shader(source, shader_file) then shader_applied = shader_applied + 1 end
                if canvas_w ~= nil then
                    if fit_item_to_canvas(item, variant.content_w, variant.content_h,
                                          canvas_w, canvas_h, name) then
                        fitted = fitted + 1
                    end
                end
                if not variant.visible and item ~= nil then
                    obs.obs_sceneitem_set_visible(item, false)
                end
            end
        end
    end

    if created_scene then obs.obs_scene_release(scene) end
    if scene_source ~= nil then obs.obs_source_release(scene_source) end

    if created == 0 then
        log_info("Nothing to do: " .. skipped .. " source(s) already exist in '" .. SCENE_NAME ..
                 "'. No changes were made.")
    elseif shader_applied == created then
        log_info("Created " .. created .. " source(s) in '" .. SCENE_NAME .. "'" ..
                 (skipped > 0 and (", skipped " .. skipped .. " that already existed") or "") ..
                 ", each carrying the unpack shader and cropped to the picture half" ..
                 (fitted > 0 and ", fitted to your canvas"
                              or ", left at native size - press Ctrl+F on each") ..
                 ". Only one matches your sender: the 1080 one is shown, the 720 one is hidden.")
    else
        log_warn("Created " .. created .. " source(s) in '" .. SCENE_NAME .. "', but the unpack " ..
                 "shader was applied to only " .. shader_applied .. " of them. The picture will " ..
                 "still appear - the left half is the colour - but transparency will not. See " ..
                 "the messages above, and set the shader by hand if needed: right-click the " ..
                 "source > Filters > + > User-defined shader, shader file " .. shader_file .. ".")
    end
    return false
end

-- ------------------------------------------------------------------ script API --

function script_description()
    return "Adds a VDO.Ninja packed stream to the '" .. SCENE_NAME .. "' scene for real-world " ..
           "testing, as sources named <name>1080 and <name>720 with the SBS unpack shader. " ..
           "Re-running is safe: an existing scene is reused and an existing source is left " ..
           "untouched.\n\n" ..
           "This is NOT the latency-measurement scene - use setup-test-scene.lua for that.\n\n" ..
           "Needs the obs-shaderfilter plugin: " .. SHADER_FILTER_PAGE
end

function script_properties()
    local props = obs.obs_properties_create()

    -- Surfaced in the Scripts panel, not only in the log: a missing or disabled plugin is
    -- the difference between "the shader is misconfigured" and "the plugin is not there",
    -- and the panel is where the user is already looking.
    local state = shader_filter_state()
    if state ~= "ready" then
        local row = obs.obs_properties_add_text(props, "shaderfilter_warning",
            shader_filter_warning_text(state), obs.OBS_TEXT_INFO)
        -- OBS paints info text NORMAL, WARNING (amber) or ERROR (red). ERROR is the only
        -- emphasis the scripting API exposes; bold is not available from a script.
        if row ~= nil and obs.obs_property_text_set_info_type ~= nil
                and obs.OBS_TEXT_INFO_ERROR ~= nil then
            pcall(obs.obs_property_text_set_info_type, row, obs.OBS_TEXT_INFO_ERROR)
        end
        -- Deliberately an editable field, not OBS_TEXT_INFO: a label cannot be selected,
        -- so the URL would be impossible to copy. Click it, Ctrl+A, Ctrl+C.
        obs.obs_properties_add_text(props, "shaderfilter_page",
            "Download page (click it, then Ctrl+A and Ctrl+C to copy)", obs.OBS_TEXT_DEFAULT)
    end

    obs.obs_properties_add_text(props, "url",
        "VDO.Ninja viewer URL (paste the link from Game Capture)", obs.OBS_TEXT_DEFAULT)
    obs.obs_properties_add_text(props, "input_name",
        "Input name (sources become <name>1080 and <name>720)", obs.OBS_TEXT_DEFAULT)

    local create_button = obs.obs_properties_add_button(props, "create", "Add sources", on_create)
    -- Blocked while the filter type is unavailable. Verified in OBS 32.2.2 that
    -- obs_property_set_enabled() greys a button out and obs_property_enabled() reads the
    -- new state back. Properties are rebuilt whenever this function runs, so installing
    -- the plugin and reloading the script enables the button.
    if create_button ~= nil and state ~= "ready" and obs.obs_property_set_enabled ~= nil then
        pcall(obs.obs_property_set_enabled, create_button, false)
    end

    return props
end

function script_defaults(settings)
    obs.obs_data_set_default_string(settings, "url", "")
    obs.obs_data_set_default_string(settings, "input_name", "")
    obs.obs_data_set_default_string(settings, "shaderfilter_page", SHADER_FILTER_PAGE)
end

function script_update(settings)
    viewer_url = obs.obs_data_get_string(settings, "url")
    input_name = obs.obs_data_get_string(settings, "input_name")
end

function script_load(settings)
    -- Which copy OBS actually loaded, stated in the log. A stale file left on disk is
    -- otherwise invisible: the log reports the line numbers of whatever ran, not its
    -- content, so an outdated script looks like a live bug in the current one.
    pcall(function()
        log_info("setup-spout-put.lua " .. SCRIPT_BUILD .. " loaded")
    end)
    -- Nothing here is allowed to abort the load: a failure in one check must not cost
    -- the user the rest of the script's diagnostics.
    pcall(function()
        local shader_file = resolve_shader_path()
        if shader_file == nil then
            log_warn("Heads up: " .. SHADER_FILE_NAME .. " is not next to this script, so the " ..
                     "shader cannot be applied. Put it in the same folder as " ..
                     "setup-spout-put.lua.")
        else
            log_info("Shader found at " .. shader_file)
        end
    end)
    pcall(function() log_shader_filter_state() end)
end
