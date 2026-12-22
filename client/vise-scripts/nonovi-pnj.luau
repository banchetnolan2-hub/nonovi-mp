-- NonoVI : test du filtre de création de VISE (étape 1 du plan « vraie
-- session commune »).
--
-- À mettre dans vodka-win64\scripts\, ou bin\scripts\ avec LarpMoreBetter. Utilise
-- uniquement l'interface documentée de VISE : vise.spawn (docs/spawn-intercept.md)
-- et vise.events. Ne touche à aucune mémoire du jeu.
--
-- Modes (touche F11 pour passer au suivant, ou événement « nonovi:pnj_mode »
-- envoyé par le plugin NonoVI, ce qui permettra au serveur de le piloter) :
--   observe    : compte les créations du jeu, ne change rien (par défaut).
--   block_peds : bloque les passants créés par le jeu.
--   block_all  : bloque passants ET véhicules créés par le jeu (test seulement).
--
-- Nos propres copies passent par la même native (VISE::_CREATE_PED) : une
-- règle de blocage les bloquerait aussi. Le plugin envoie donc
-- « nonovi:pnj_gate » {open=true} juste avant de créer une copie et
-- {open=false} juste après ; la règle est retirée le temps de la création.
--
-- Toutes les secondes, le script envoie ses compteurs au plugin par
-- « nonovi:pnj_stats » (audit de désynchronisation, page de diagnostic).

-- Pas F10 : LarpMoreBetter (et d'autres portages) y ouvrent leurs réglages.
local TOGGLE_KEY = "F11"
local ORDER = { "observe", "block_peds", "block_all" }
local CODE = { observe = 1, block_peds = 2, block_all = 3 }

local mode = "observe"
local block_tokens = {}
local gate_open = false
-- Créations du jeu vues par le filtre Luau, qui ne tourne que sur le fil du
-- script : si ces nombres suivent ped_seen / vehicle_seen (tous fils), le jeu
-- crée sur ce fil.
local script_thread_peds = 0
local script_thread_vehicles = 0

if not vise.spawn or not vise.spawn.available() then
    vise.log("[nonovi-pnj] filtre de création VISE indisponible : rien à tester")
    return
end

local function remove_blocks()
    for _, tok in ipairs(block_tokens) do
        vise.spawn.remove(tok)
    end
    table.clear(block_tokens)
end

local function add_block(kind)
    local tok, err = vise.spawn.add_rule({ kind = kind, action = "block", priority = 0 })
    if type(tok) == "number" then
        table.insert(block_tokens, tok)
    else
        vise.log("[nonovi-pnj] règle de blocage " .. kind .. " refusée : " .. tostring(err))
    end
end

-- Pose les règles du mode courant (sauf porte ouverte pour une copie).
local function apply()
    remove_blocks()
    if gate_open then
        return
    end
    if mode == "block_peds" or mode == "block_all" then
        add_block("ped")
    end
    if mode == "block_all" then
        add_block("vehicle")
    end
end

local function set_mode(m)
    if CODE[m] == nil then
        vise.log("[nonovi-pnj] mode inconnu : " .. tostring(m))
        return
    end
    mode = m
    apply()
    vise.log("[nonovi-pnj] mode : " .. mode)
end

-- Filtre qui ne bloque rien : il compte, et sa présence fait installer à
-- VISE ses crochets de création du jeu (sans aucun filtre, VISE ne les pose
-- pas et aucun événement « vise:*_spawn » n'arrive). Priorité basse = passe
-- avant les règles de blocage.
local ok, err = vise.spawn.on_spawn(function(req)
    if req.source == "game_hook" then
        if req.kind == "ped" then
            script_thread_peds += 1
        elseif req.kind == "vehicle" then
            script_thread_vehicles += 1
        end
    end
    return nil
end, "any", -100)
if not ok then
    vise.log("[nonovi-pnj] filtre d'observation refusé : " .. tostring(err))
end

vise.events.on("nonovi:pnj_gate", function(p)
    local open = type(p) == "table" and p.open == true
    if open ~= gate_open then
        gate_open = open
        apply()
    end
end)

vise.events.on("nonovi:pnj_mode", function(p)
    if type(p) == "table" and type(p.mode) == "string" then
        set_mode(p.mode)
    end
end)

vise.on_unload(function(_reason)
    remove_blocks()
end)

local last_stats = 0.0
local clock = 0.0
vise.on_tick(function(dt)
    clock += dt
    if vise.input.just_pressed(TOGGLE_KEY) then
        local i = table.find(ORDER, mode) or 1
        set_mode(ORDER[(i % #ORDER) + 1])
    end
    if clock - last_stats >= 1.0 then
        last_stats = clock
        local s = vise.spawn.stats()
        vise.events.emit("nonovi:pnj_stats", {
            mode = CODE[mode],
            ped_hook = s.game_ped_hook_active == true,
            vehicle_hook = s.game_vehicle_hook_active == true,
            ped_seen = s.ped_seen or 0,
            ped_blocked = s.ped_blocked or 0,
            vehicle_seen = s.vehicle_seen or 0,
            vehicle_blocked = s.vehicle_blocked or 0,
            script_thread_peds = script_thread_peds,
            script_thread_vehicles = script_thread_vehicles,
        })
    end
end)

vise.log("[nonovi-pnj] chargé, mode « observe » (" .. TOGGLE_KEY .. " pour changer)")
