-- YorkEngine's currently implemented Luau API. Forces use N, torque N m,
-- angles radians, and local frames are relative to the nearest positional parent.
-- Project modules are required by root-relative names from src/, e.g. require("rig").
-- Quaternions are (w, x, y, z) and normalize on construction. These declarations
-- are definitions for Luau tooling, not executable source.

export type Vector3 = vector
export type BodyMode = "Static" | "Dynamic" | "Kinematic"

declare extern type Quaternion with
    read W: number
    read X: number
    read Y: number
    read Z: number
end

declare extern type Color3 with
    read R: number
    read G: number
    read B: number
end

declare extern type PFrame with
    read Position: Vector3
    read Rotation: Quaternion
end

declare extern type EnumItem with
    read Name: string
    read Value: number
end

declare extern type Connection with
    read Connected: boolean
    function Disconnect(self): ()
end

declare extern type Signal with
    function Connect(self, callback: () -> ()): Connection
end

declare extern type StepSignal with
    function Connect(self, callback: (number) -> ()): Connection
end

declare extern type ActionSignal with
    function Connect(self, callback: (string, EnumItem) -> ()): Connection
end

declare extern type ActionChangedSignal with
    function Connect(self, callback: (string, EnumItem, Vector3) -> ()): Connection
end

declare extern type KeyPressSignal with
    function Connect(self, callback: (string) -> ()): Connection
end

declare extern type YorkInstance with
    Name: string
    Parent: YorkInstance?
    function Destroy(self): ()
    function GetChildren(self): {YorkInstance}
    function GetDescendants(self): {YorkInstance}
    function FindFirstChild(self, name: string): YorkInstance?
    function IsDescendantOf(self, ancestor: YorkInstance): boolean
end

export type DirectionalActionBinding = {
    Up: EnumItem?,
    Down: EnumItem?,
    Left: EnumItem?,
    Right: EnumItem?,
    Forward: EnumItem?,
    Backward: EnumItem?,
}

export type ActionBinding = {
    Key: EnumItem?,
    Keys: {EnumItem}?,
    Direction: DirectionalActionBinding?,
}

-- Mouse buttons are Enum.KeyCode items (MouseButton1 is left, MouseButton2 is
-- right, MouseButton3 is middle), so IsKeyDown, WasKeyPressed, OnKeyPress, and
-- RegisterAction bindings accept them exactly like keys and gamepad buttons.
declare extern type InputService with
    read ActionChanged: ActionChangedSignal
    -- OnActionPress is a filtered view of ActionChanged that only delivers
    -- Enum.InputActionState.Pressed for one action.
    function OnActionPress(self, action: string): ActionSignal
    function OnKeyPress(self, key: EnumItem): KeyPressSignal
    function RegisterAction(self, action: string, binding: EnumItem | {EnumItem} | ActionBinding): boolean
    function UnregisterAction(self, action: string): boolean
    function HasAction(self, action: string): boolean
    function SetActionEnabled(self, action: string, enabled: boolean): boolean
    function IsActionEnabled(self, action: string): boolean
    function IsActionDown(self, action: string): boolean
    function WasActionPressed(self, action: string): boolean
    function GetActionDirection(self, action: string): Vector3
    function IsKeyDown(self, key: EnumItem): boolean
    function WasKeyPressed(self, key: EnumItem): boolean
    function GetGamepadAxis(self, axis: EnumItem): number
    function GetMouseDelta(self): Vector3
    function GetScrollDelta(self): Vector3
    function GetMousePosition(self): Vector3
    -- IsMouseCaptured is true only while the behavior is LockCenter, and
    -- SetMouseCaptured(true/false) switches to LockCenter/Default.
    function IsMouseCaptured(self): boolean
    function SetMouseCaptured(self, captured: boolean): ()
    -- Enum.MouseBehavior.Default shows a free cursor. LockCenter hides it and
    -- delivers unbounded deltas. LockCurrentPosition does the same, but
    -- GetMousePosition stays where the cursor was when the lock began and the
    -- cursor reappears there on release, e.g. to drag a camera while a button
    -- is held. The most recent of SetMouseBehavior and SetMouseCaptured wins.
    function GetMouseBehavior(self): EnumItem
    function SetMouseBehavior(self, behavior: EnumItem): ()
end

declare extern type WindowService with
    function SetPosition(self, x: number, y: number): ()
    function GetPosition(self): Vector3
    function SetSize(self, width: number, height: number): ()
    function GetSize(self): Vector3
    function GetFramebufferSize(self): Vector3
    function SetFullscreen(self, enabled: boolean): ()
    function IsFullscreen(self): boolean
    function SetBorderless(self, enabled: boolean): ()
    function IsBorderless(self): boolean
    function SetResizable(self, enabled: boolean): ()
    function IsResizable(self): boolean
    function SetTitle(self, title: string): ()
    function Minimize(self): ()
    function Maximize(self): ()
    function Restore(self): ()
    function Focus(self): ()
    function RequestAttention(self): ()
    function Close(self): ()
end

export type GraphicsSettings = {
    Preset: string,
    AntiAliasing: string,
    TaaFeedback: number,
    Sharpness: number,
    RenderScale: number,
    ShadowResolution: number,
    FoliageDetail: number,
    TerrainDetail: number,
    PixelBudget: number,
    LampShadowResolution: number,
    ModelDetail: number,
    Bloom: boolean,
    AmbientOcclusion: boolean,
    Reflections: boolean,
    SunRays: boolean,
    SoftShadows: boolean,
    MotionBlur: boolean,
    DepthOfField: boolean,
}

-- The player's quality choices (a scene authors its look; this caps and
-- shapes it). Setters return false, changing nothing, for an out-of-range
-- or unknown value. Changing any value makes GetPreset return "Custom"
-- unless the result matches a preset exactly.
-- The engine's own interfaces (F9 debug panel, kick/error notices). Games may switch
-- off any that are not forced; the debug panel is always available.
declare extern type ShellUiItem with
    read Name: string
    read Value: number
end

export type LoadingPhase = "Starting" | "Renderer" | "Materials" | "Project" | "Ready"
export type LoadingMark = { Name: string, Time: number }
-- An asset being worked on now. Progress is of its decoding, 0..1; Step says what
-- is being done ("Reading", "Decoding textures", "Preparing meshes", "Uploading", ...).
export type LoadingAsset = {
    Id: string,
    Name: string,
    Kind: "Model" | "Motion" | "Image",
    Step: string,
    Progress: number,
    Bytes: number,
}
export type LoadingDetails = {
    Phase: LoadingPhase,
    Stage: string,
    Elapsed: number,
    -- Of every asset asked for so far: 0..1 by size, and how many.
    Progress: number,
    Total: number,
    Loaded: number,
    Failed: number,
    Pending: number,
    BytesTotal: number,
    BytesLoaded: number,
    -- The largest first.
    Current: { LoadingAsset },
}
declare extern type LoadingPhaseSignal with
    function Connect(self, callback: (LoadingPhase) -> ()): Connection
end
declare extern type SceneNameSignal with
    function Connect(self, callback: (string) -> ()): Connection
end
-- What the engine is loading between launch and a playable game. Phases only
-- move forward; PhaseChanged and Ready fire on the script thread, each frame,
-- for the phases entered since the last one.
declare extern type LoadingService with
    function GetPhase(self): LoadingPhase
    -- What is happening now, in words fit for a loading screen.
    function GetStage(self): string
    -- 0..1 across the phases.
    function GetProgress(self): number
    -- Everything at once, assets included: counts, bytes and what is loading now. It goes on
    -- after Ready, for whatever the game loads later.
    function GetDetails(self): LoadingDetails
    function IsReady(self): boolean
    -- Seconds since the process started.
    function GetElapsed(self): number
    -- Every stage the engine has marked so far, with seconds since the process started.
    function GetTimeline(self): { LoadingMark }
    -- True from SceneService:LoadScene until the new scene is in the World.
    function IsSceneLoading(self): boolean
    -- 0..1 over the assets the scene being loaded still needs.
    function GetSceneProgress(self): number
    read PhaseChanged: LoadingPhaseSignal
    read Ready: Signal
    -- Fires with the scene's name once it has replaced the old one.
    read SceneLoaded: SceneNameSignal
end

export type AssetStatus = "Unloaded" | "Queued" | "Loading" | "Ready" | "Failed"
export type AssetInfo = {
    Id: string,
    Kind: "Model" | "Motion" | "Image",
    Status: AssetStatus,
    -- What the loaded asset keeps in memory (system and GPU), and the size of its file.
    CpuBytes: number,
    GpuBytes: number,
    SourceBytes: number,
    Error: string?,
}
export type AssetMemoryTotals = {
    CpuBytes: number,
    GpuBytes: number,
    -- The process's physical memory; on Apple silicon this includes the GPU's.
    ProcessBytes: number,
    Loaded: number,
    Pending: number,
    Failed: number,
}
declare extern type LoadCompletedSignal with
    function Connect(self, callback: (success: boolean) -> ()): Connection
end
-- A set of assets on their way in. Decoding runs on other threads; nothing here blocks.
declare extern type LoadHandle with
    -- 0..1, weighted by file size.
    function GetProgress(self): number
    function GetLoaded(self): number
    function GetFailed(self): number
    function GetTotal(self): number
    function IsDone(self): boolean
    -- Holds the calling task (run it in task.spawn) until every asset has loaded or failed.
    -- True if all of them loaded.
    function Wait(self): boolean
    -- Stops Completed from firing; assets already queued still finish loading.
    function Cancel(self): ()
    read Completed: LoadCompletedSignal
end
declare extern type AssetIdSignal with
    function Connect(self, callback: (id: string, error: string?) -> ()): Connection
end
-- Everything that loads from an asset ID: models (with their clips), motion databases, and the
-- pictures the UI and SetWounds use. A picture is loaded ahead only when asked for here; one that
-- was not is read when it is first drawn, which holds up that frame.
-- The game's own assets start loading as soon as the window is up; MeshAsset (and the
-- skin and bounds with it) set on an asset that is not loaded yet returns at once, and the
-- part draws nothing until the asset arrives a few frames later.
declare extern type AssetService with
    -- One asset ID or a list. An ID that is unknown or not loadable counts as failed.
    function Load(self, assets: string | { string }): LoadHandle
    function CreateGroup(self, name: string, assets: { string }): ()
    function LoadGroup(self, name: string): LoadHandle
    function GetGroups(self): { string }
    function GetStatus(self, asset: string): AssetStatus
    function IsLoaded(self, asset: string): boolean
    -- A loaded asset (or every asset of a group) is freed; false if any is in use by a MeshPart,
    -- shared with the landscape, or not loaded.
    function Unload(self, assetOrGroup: string): boolean
    function List(self): { AssetInfo }
    -- Totals, or one asset's record (nil if the asset has never been asked for).
    function GetMemory(self): AssetMemoryTotals
    function GetMemory(self, asset: string): AssetInfo?
    -- A warning is logged once when loaded assets pass it. 0 = none. Bytes.
    function SetBudget(self, kind: "Cpu" | "Gpu", bytes: number): ()
    function GetBudget(self, kind: "Cpu" | "Gpu"): number
    read AssetLoaded: AssetIdSignal
    read AssetFailed: AssetIdSignal
end

declare extern type ShellService with
    SetEnabled: (self: ShellService, item: ShellUiItem, enabled: boolean) -> boolean
    IsEnabled: (self: ShellService, item: ShellUiItem) -> boolean
    IsForced: (self: ShellService, item: ShellUiItem) -> boolean
    GetAll: (self: ShellService) -> { ShellUiItem }
end

-- A typed packet field. Build them with game.Net.Int, Net.String, Net.Vector3, ...
declare extern type NetSignal with
    function Connect(self, callback: (...any) -> ()): Connection
end

declare extern type NetType with
end

declare extern type NetPlayer with
    read Name: string
    read UserId: number
    Kick: (self: NetPlayer, reason: string?) -> ()
    GetPing: (self: NetPlayer) -> number
end

-- An Event has no return value; a Function returns a value of its declared type.
-- Call a Function from a task thread (task.spawn): it waits for the reply and returns
-- (value) or (nil, message).
declare extern type NetPacket with
    FireServer: (self: NetPacket, args: any) -> ()
    FireClient: (self: NetPacket, player: NetPlayer, args: any) -> ()
    FireAllClients: (self: NetPacket, args: any) -> ()
    InvokeServer: (self: NetPacket, args: any) -> (any?, string?)
    InvokeClient: (self: NetPacket, player: NetPlayer, args: any) -> (any?, string?)
    read OnServerEvent: NetSignal
    read OnClientEvent: NetSignal
    OnServerInvoke: ((player: NetPlayer, args: any) -> any)?
    OnClientInvoke: ((player: NetPlayer, args: any) -> any)?
end

declare extern type NetworkService with
    Event: (self: NetworkService | string, nameOrSpec: any, spec: any?) -> NetPacket
    Function: (self: NetworkService | string, nameOrSpec: any, spec: any?) -> NetPacket
    Bool: () -> NetType
    Int: (min: number, max: number) -> NetType
    UInt: (max: number) -> NetType
    Float: (min: number, max: number, step: number?) -> NetType
    String: (maxLength: number) -> NetType
    Bytes: (maxLength: number) -> NetType
    Vector3: (range: number?, step: number?) -> NetType
    Quaternion: () -> NetType
    Color3: () -> NetType
    Instance: (className: string?) -> NetType
    Optional: (inner: NetType) -> NetType
    Array: (inner: NetType, maxCount: number) -> NetType
    Struct: (fields: { [string]: NetType }) -> NetType
    IsServer: () -> boolean
    IsClient: () -> boolean
    GetRole: () -> string
    GetPlayers: () -> { NetPlayer }
    GetLocalPlayer: () -> NetPlayer?
    Kick: (self: NetworkService, player: NetPlayer, reason: string?) -> ()
    SetViewpoint: (self: NetworkService, player: NetPlayer, position: vector) -> ()
    SetReplication: (self: NetworkService, instance: any, mode: string) -> ()
    -- Hands a part's simulation to one player: they run its physics and report where it is; the server
    -- validates each report (speed, finiteness, rate) and shows the result to everyone else. nil takes it back.
    SetNetworkOwner: (self: NetworkService, instance: any, player: NetPlayer?) -> ()
    GetNetworkOwner: (self: NetworkService, instance: any) -> NetPlayer?
    -- True on the owning client (and for the host's own player); on a server, true if the host owns it.
    IsNetworkOwner: (self: NetworkService, instance: any) -> boolean
    -- Before the game starts: true (the default) replicates the World to clients; false leaves it local, so
    -- the game talks in packets alone and every process simulates what its own scripts made.
    ReplicateWorld: (on: boolean) -> ()
    -- Changing role while the game runs (a menu's Host / Join / Leave). Each drops the current link first.
    -- Host(port?, lobby?): this process becomes the server and a player; `lobby` is shown to FindHosts.
    Host: (port: number?, lobby: string?) -> (boolean, string?)
    -- Join("host[:port]"): returns at once; Connected or ConnectFailed follows.
    Join: (address: string) -> (boolean, string?)
    -- The name the next Host or Join goes by.
    SetName: (name: string) -> ()
    -- Back to single player.
    Leave: () -> ()
    -- Asks the LAN for hosts of this game; GetHosts is what has answered so far (a moment later).
    FindHosts: () -> boolean
    GetHosts: () -> { { Name: string, Lobby: string, Address: string, Players: number, MaxPlayers: number } }
    IsLinked: () -> boolean
    read PlayerAdded: NetSignal
    read PlayerRemoving: NetSignal
    read Disconnected: NetSignal
    read Connected: NetSignal
    read ConnectFailed: NetSignal
end

declare extern type GraphicsService with
    -- "Low" | "Medium" | "High" | "Ultra" (or "Custom" once edited);
    -- "Auto" is accepted too: the one this machine should run smoothly
    function GetPreset(self): string
    function GetPresets(self): { string }
    function ApplyPreset(self, name: string): boolean
    -- "Off" | "FXAA" | "TAA". TAA also upsamples a render-scaled image.
    function GetAntiAliasing(self): string
    function SetAntiAliasing(self, mode: string): boolean
    -- 0 = automatic, otherwise 0.25 .. 1 of the window's pixels.
    function GetRenderScale(self): number
    function SetRenderScale(self, scale: number): boolean
    -- Shadow atlas edge in texels, 512 .. 8192 (0 = renderer default).
    function GetShadowResolution(self): number
    function SetShadowResolution(self, texels: number): boolean
    function GetFoliageDetail(self): number
    function SetFoliageDetail(self, scale: number): boolean
    function GetTerrainDetail(self): number
    function SetTerrainDetail(self, scale: number): boolean
    -- TAA history weight 0 .. 0.97, and the post-resolve sharpening 0 .. 1.
    function GetTaaFeedback(self): number
    function SetTaaFeedback(self, feedback: number): boolean
    function GetSharpness(self): number
    function SetSharpness(self, amount: number): boolean
    -- "Bloom" | "AmbientOcclusion" | "Reflections" | "SunRays" | "SoftShadows" | "MotionBlur" | "DepthOfField".
    -- false means never, whatever the scene asks for.
    function GetEffect(self, name: string): boolean
    function SetEffect(self, name: string, enabled: boolean): boolean
    function GetSettings(self): GraphicsSettings
    -- Missing keys keep their value; numbers are clamped to their ranges.
    function SetSettings(self, settings: GraphicsSettings): ()
    -- Renders one frame of the World from `camera` (nil = the current camera) into an
    -- offscreen width x height image (default: the window's size, max 8192) and reads it
    -- back. Any Camera works, parented or not. The window's own view is unaffected; the
    -- UI is drawn only when includeUi is true. Errors on a headless (server) engine.
    function Capture(self, camera: Camera?, width: number?, height: number?, includeUi: boolean?): Image
    -- Capture + Image:Save in one call. Returns the file written.
    function Screenshot(self, path: string, camera: Camera?, width: number?, height: number?, includeUi: boolean?): string
end

-- A captured frame (game.Graphics:Capture): 8-bit RGBA, (0, 0) is the top-left pixel.
declare extern type Image with
    read Width: number
    read Height: number
    function GetPixel(self, x: number, y: number): Color3
    -- The mean colour of every pixel.
    function Average(self): Color3
    -- Mean absolute channel difference to another image of the same size, 0 (same) .. 1.
    function Difference(self, other: Image): number
    -- Writes a PNG under the project folder (".png" is added if the path has no extension);
    -- under `york test`, under the test output folder. Returns the file written.
    function Save(self, path: string): string
end

declare extern type FileSystem with
    function ReadFile(self, path: string): string
    function WriteFile(self, path: string, contents: string): ()
    function AppendFile(self, path: string, contents: string): ()
    function FileExists(self, path: string): boolean
    function DirectoryExists(self, path: string): boolean
    function CreateDirectory(self, path: string): ()
    function DeleteFile(self, path: string): boolean
    function DeleteDirectory(self, path: string): boolean
    function ListDirectory(self, path: string): {string}
    function GetFileSize(self, path: string): number
end

declare extern type ContactResult with
    read A: YorkInstance
    read B: YorkInstance
    read Position: Vector3
    read Normal: Vector3
    read Impulse: number
end

declare extern type RaycastResult with
    read Position: Vector3
    read Normal: Vector3
    read Distance: number
    read Instance: YorkInstance?
end

-- A jointed figure whose muscles the engine works out itself, every physics tick, after
-- PreSimulation. Each joint has two motors: `Muscle` pulls the child bone to a target rotation,
-- led so that it settles there under the load, and `Zone` pushes back near the ends of `Limit`.
-- Bones are numbered as listed, from 1. Rotations are of the child's joint frame in the
-- parent's; the bend is about that frame's X axis (rad).
export type MuscleBone = {
    Part: YorkInstance,
    Mass: number,
    -- About the part's own X, Y and Z (kg m^2).
    Inertia: Vector3,
}
export type MuscleLimit = {
    Lower: number, Upper: number, LowerZone: number, UpperZone: number,
    Swing: number, SwingZone: number,
    -- N m at the end of a zone, and its damping there.
    Strength: number, Damping: number,
}
export type MuscleJoint = {
    Parent: number, Child: number,
    -- MotorConstraints between the two parts.
    Muscle: YorkInstance, Zone: YorkInstance,
    ParentFrame: Quaternion, ChildFrame: Quaternion,
    -- The joint, in the parent part's frame.
    Anchor: Vector3,
    -- The bones it carries, the child among them.
    Carried: { number },
    Limit: MuscleLimit,
}
export type MuscleRig = {
    Bones: { MuscleBone },
    Joints: { MuscleJoint },
    Substep: number?, Softest: number?, LeadMost: number?,
}
-- What is asked of the joints. Every list has an entry for each joint (Spins and SpinHolds: for
-- each bone), in order (false for none); a list left out leaves that as it was.
export type MuscleAsks = {
    Targets: { Quaternion }?,
    -- For a script that decides less often than the physics ticks: the targets go to these evenly
    -- over the next `GoalTicks` ticks (1), then stay there. Targets ends a goal under way.
    Goals: { Quaternion }?,
    GoalTicks: number?,
    -- Every tick each bone's angular velocity (rad/s, world) is drawn to its spin at `SpinRate`
    -- (1/s), by its hold (0..1). It goes on until the hold is false or 0.
    Spins: { Vector3 | boolean }?,
    SpinHolds: { number | boolean }?,
    SpinRate: number?,
    Stiffness: { number }?,
    Damping: { number }?,
    -- 0..1: given way, softer but as well damped.
    Yield: { number | boolean }?,
    -- On the child bone (world, N m), in place of holding up what the joint carries.
    Torques: { Vector3 | boolean }?,
    Eased: { Vector3 | boolean }?,
    -- Holds only its twist about upright.
    Loose: { boolean }?,
    -- A joint is left alone until it is made active.
    Active: { boolean }?,
    Compensate: boolean?,
    Substep: number?,
    Softest: number?,
}
declare extern type Muscles with
    function Drive(self, asks: MuscleAsks): ()
    -- The damping the joint's muscle had on the last tick.
    function GetDamping(self, joint: number): number
    -- What its motors were last told: stiffness, damping and target of the muscle, then of the zone.
    function GetDrive(self, joint: number): (number, number, Quaternion, number, number, Quaternion)
    function SetEnabled(self, enabled: boolean): ()
    -- They last until this is called.
    function Destroy(self): ()
end

declare extern type World extends YorkInstance with
    -- The runtime owns the World: it cannot be destroyed or reparented.
    read Destroy: nil
    read Parent: nil
    Gravity: Vector3
    -- `ignored`: one Instance to skip, or a CollisionGroup number to skip every
    -- part in that group (a figure's own body).
    function Raycast(self, origin: Vector3, direction: Vector3, maxDistance: number, ignored: (YorkInstance | number)?): RaycastResult?
    -- One ray per origin along a shared direction. Entry i is what Raycast(origins[i], ...) would
    -- return, or false for a miss; the array is dense and in input order.
    function RaycastBatch(self, origins: { Vector3 }, direction: Vector3, maxDistance: number, ignored: (YorkInstance | number)?): { RaycastResult | boolean }
    -- Each part's local PFrame, in input order: the values reading `part.PFrame` one by one gives.
    function GetPartFrames(self, parts: { YorkInstance }): { PFrame }
    function AddMuscles(self, rig: MuscleRig): Muscles
    -- Applies drive commands in order: entry {motor, stiffness, damping, target?} is
    -- motor:SetResponse then, when a target is given, motor:SetTarget(target).
    function SetMotorDrives(self, commands: { { any } }): ()
    -- Body pairs the solver held apart during the last fixed tick, with the
    -- normal impulse (N s) it applied, summed over substeps and contact points.
    -- The normal points from A toward B. Pairs below minimumImpulse are left out.
    -- `about`: only the contacts of this part, or of the parts in this CollisionGroup.
    function GetContacts(self, minimumImpulse: number?, about: (YorkInstance | number)?): {ContactResult}
end

declare extern type PositionalInstance extends YorkInstance with
    Position: Vector3
    PFrame: PFrame
    read WorldPFrame: PFrame
    -- The World frame, as a Model's pivot is.
    function GetPivot(self): PFrame
    function PivotTo(self, frame: PFrame): ()
end

-- Groups Instances and moves them as one. Not positional itself: children
-- keep their own frames. The pivot is the PrimaryPart's frame when set,
-- otherwise WorldPivot (which starts at the centre of the first parts added).
declare extern type Model extends YorkInstance with
    PrimaryPart: Part?
    WorldPivot: PFrame
    function GetPivot(self): PFrame
    -- Moves every positional Instance inside so the pivot lands on `frame`.
    function PivotTo(self, frame: PFrame): ()
    function MoveTo(self, position: Vector3): ()
    function TranslateBy(self, offset: Vector3): ()
    -- The box around every part, oriented like the pivot: its centre frame
    -- and its size.
    function GetBoundingBox(self): (PFrame, Vector3)
    function GetExtentsSize(self): Vector3
end

declare extern type Camera extends PositionalInstance with
    FieldOfView: number
    read NearPlane: number
    read FarPlane: number
end

-- Engine-owned camera selector. Every World has one named "Observer"; Play
-- renders from CurrentCamera. Switch a cutscene's Camera in and out here.
declare extern type Observer extends YorkInstance with
    CurrentCamera: Camera?
end

declare extern type Light extends PositionalInstance with
end

-- A screen vignette. Anywhere in the World it tints and blurs the edges of the
-- view, drawn over the finished scene; several stack in the order added.
declare extern type Vignette extends YorkInstance with
    -- 0..1: how far the edge is tinted toward Color.
    Intensity: number
    -- The tint: black darkens, red reads as hurt.
    Color: Color3
    -- 0..1.5: where it starts, 0 the centre of the screen and 1 its corners.
    Radius: number
    -- 0..2: how far past Radius it takes to reach full.
    Softness: number
    -- 0..1: how far the edge is blurred.
    Blur: number
    Enabled: boolean
end

-- Procedural hills: a square heightfield centred on the World origin. Put a
-- Forest and Grass inside it to dress it.
declare extern type Terrain extends YorkInstance with
    -- Metres across.
    Size: number
    -- Height samples per side (65-2049).
    Resolution: number
    -- Metres from the lowest valley to the highest hill top.
    Height: number
    -- Metres: the width of a typical hill.
    HillScale: number
    Seed: number
    -- Metres around the origin kept nearly flat.
    FlatRadius: number
    -- Ground height at world (x, z).
    function GetHeight(self, x: number, z: number): number
    function GetNormal(self, x: number, z: number): Vector3
end

-- Trees scattered over the parent Terrain from a model whose nodes are named
-- "<variant>_LOD<n>", drawn instanced by distance.
declare extern type Forest extends YorkInstance with
    -- Built-in options are "builtin:birch" and "builtin:small-tree".
    TreeAsset: string
    Count: number
    Seed: number
    MinScale: number
    MaxScale: number
    -- Degrees: no trees on steeper ground.
    MaxSlope: number
    -- Metres around the origin left clear.
    ClearRadius: number
    Lod1Distance: number
    Lod2Distance: number
    BillboardDistance: number
    DrawDistance: number
    -- Metres of canopy sway per m/s of wind.
    WindSway: number
    -- Metres of leaf flutter per m/s of wind.
    LeafFlutter: number
    -- Trees within `radius` (horizontally) of a point, for collision: where
    -- each stands, a nominal trunk radius, its scale, yaw (radians about +Y)
    -- and variant number (the model's tree it draws is Variant % its count).
    function GetTreesNear(self, position: Vector3, radius: number): { { Position: Vector3, Radius: number, Scale: number, Yaw: number, Variant: number } }
    -- A hand-placed tree (its height follows the Terrain), kept alongside the
    -- scattered ones; Count = 0 leaves only placed trees. Variant picks the
    -- model's tree (wrapping), yaw is radians.
    function PlaceTree(self, position: Vector3, scale: number?, yaw: number?, variant: number?): ()
    function ClearPlacedTrees(self): ()
end

-- Grass, ground cover and wildflowers over the parent Terrain, around the camera.
declare extern type Grass extends YorkInstance with
    -- Clumps per square metre near the camera (0-80; each ~30 blades).
    Density: number
    -- Metres around the camera that grass is drawn (to 200; dense to 30).
    Radius: number
    -- 0..1: wildflowers in drifts.
    Flowers: number
    Seed: number
    BladeHeight: number
    Color: Color3
    MaxSlope: number
    WindSway: number
    -- Transient bend and optional blood tint; callers replace interactions each frame.
    function Interact(self, position: Vector3, radius: number, pressure: number, blood: boolean?): ()
    function ClearInteractions(self): ()
    -- Blood that lands on the blades and stays: clumps within `radius` are
    -- stained by `amount` (0..1, adding up). Kept until ClearStains.
    function Stain(self, position: Vector3, radius: number, amount: number): ()
    function ClearStains(self): ()
end

-- What a Fluid is made of: its physics in real units and its look. Setting
-- Preset to a named liquid sets every property (and the values behind them:
-- stiffness, the colour of a turbid body, how its stains dry); changing any
-- property afterwards makes it "Custom".
declare extern type FluidMaterial extends YorkInstance with
    -- "Custom", "Water", "Blood", "Honey", "Gelatin", "Oil" or "Mud".
    Preset: string
    -- kg/m^3.
    Density: number
    -- Pa*s (water 0.001, honey 10).
    Viscosity: number
    -- Pa: below this stress it does not flow (mud, a gel).
    YieldStress: number
    -- Pa: shear modulus; above 0 an elastic gel that wobbles and holds its shape.
    Elasticity: number
    -- N/m (water 0.072).
    SurfaceTension: number
    -- The colour light keeps through 1 / Absorption metres of it.
    Color: Color3
    -- Per metre: how strongly it tints what is seen through it.
    Absorption: number
    -- 0 clear .. 1 opaque, lit as its colour (mud).
    Opacity: number
    IndexOfRefraction: number
    Roughness: number
end

-- A body of liquid (blood, a pour, a spill) anywhere in the World. Every
-- Fluid is simulated together on the GPU (MLS-MPM, 7.5 mm particles)
-- against the parts and Terrain near it and drawn as one liquid surface.
-- Its Material says what it is; at most 15 Fluids hold liquid at once.
-- Without a GPU, emits are accepted and nothing is simulated.
declare extern type WaterBody extends YorkInstance with
    -- Centre of the box of water; its top face is the rest level, its
    -- bottom the bed. Size is x and z across, y the depth in metres.
    Position: Vector3
    Size: Vector3
    -- The liquid (nil: its first FluidMaterial child, else water); its
    -- density sets the buoyancy.
    Material: FluidMaterial?
    -- m/s: the water's own flow (a river's current).
    Current: Vector3
    -- Waves come from the wind: speed in m/s at 10 m (0 is flat), the
    -- direction it blows toward in degrees from +X to +Z, and the fetch
    -- (metres of open water it crossed; waves grow with it).
    WindSpeed: number
    WindDirection: number
    Fetch: number
    -- Multiplier on every wave's height, and the seed of their phases.
    WaveScale: number
    Seed: number
    -- Flow simulates the water as a height field: a pond finds its level
    -- and carries waves; a river is fed FlowRate m^3/s at the side Current
    -- points away from, runs down a bed falling BedSlope metres a metre
    -- (Roughness is Manning's n) and leaves by the far side. CellSize is
    -- the grid in metres (coarser if the water is very large).
    Flow: boolean
    -- The bed is the World's Terrain under the water: a sea or lake over real
    -- ground (it stands where the ground is below its level; waves grow as
    -- the water shallows and flatten at the shore), or a river that runs
    -- downhill over it. Without it the bed is flat (or sloped by BedSlope).
    UseTerrain: boolean
    CellSize: number
    FlowRate: number
    BedSlope: number
    Roughness: number
    -- The surface height at (x, z) (rest level, flow and waves), nil off the body.
    function GetSurfaceHeight(self, x: number, z: number): number?
    -- Runs the water ahead by `seconds` (0-3600): its waves and, with Flow,
    -- the height field, as if that long had passed. A river takes minutes to
    -- establish from still water; call this once so it is already flowing.
    function Simulate(self, seconds: number): ()
    -- The water's velocity at a point: current, flow and wave motion.
    function GetVelocity(self, point: Vector3): Vector3
    -- Whether a point is under the surface and over the bed.
    function IsSubmerged(self, point: Vector3): boolean
end
declare extern type FluidImpactedSignal with
    function Connect(self, callback: (position: Vector3, normal: Vector3, speed: number, volume: number, hit: YorkInstance?) -> ()): Connection
end

-- Gives off particles: dust, sparks, smoke, mist, chips, auras. An effect is
-- a list of layers (up to 16), each a table of any of:
--   Kind = "Soft" | "Smoke" | "Dust" | "Spark" | "Droplet" | "Mist" | "Chip" |
--          "Leaf" | "Flame" | "Ring" | "Flash" | "Star"
--   Count (at each Burst), Rate (a second while Enabled), Delay, Life, LifeSpread
--   Radius, Ring, Height (where they start, m), Speed, SpeedSpread, Spread
--   (radians round the frame's forward), Outward, Rise, Inherit
--   Gravity (times the World's), Drag, Turbulence, TurbulenceScale, Orbit, Pull
--   Size, SizeEnd, SizeSpread, Stretch (s of its travel), Spin
--   Color, ColorEnd (Vector3, linear), Alpha, AlphaEnd, FadeIn
--   Glow (0: lit by the scene), Additive 0..1, Lit, Softness
--   Bounce 0..1, Dies (where it hits), Attached (moves with the emitter)
--   Trail (s of ribbon), TrailWidth, TrailKind (0 soft, 1 blade, 2 wisp)
declare extern type ParticleEmitter extends YorkInstance with
    Enabled: boolean
    Scale: number
    Speed: number
    Tint: Color3
    function SetLayers(self, layers: { { [string]: number | string | boolean | Vector3 } }): ()
    -- Every layer's Count, times `amount` (1), thrown out at `frame`.
    function Burst(self, frame: PFrame, velocity: Vector3?, amount: number?): ()
    -- Where it gives them off while Enabled; call it as what it follows moves.
    function SetFrame(self, frame: PFrame): ()
    -- A blade's edge this frame, joined to the last one as a ribbon.
    function Sweep(self, root: Vector3, tip: Vector3, color: Vector3, life: number, glow: number, last: boolean?): ()
    function Clear(self): ()
    function GetParticleCount(self): number
end
declare extern type Fluid extends YorkInstance with
    -- The FluidMaterial it is made of (nil: its first FluidMaterial child, else water).
    Material: FluidMaterial?
    -- Metres: the drawn radius of a particle at rest (larger melts drops
    -- into one smooth surface); the simulation is unaffected.
    ParticleSize: number
    MaxParticles: number
    -- Seconds a particle lives (0 = until cleared or out of the world).
    Lifetime: number
    -- Fast drops that fly off on their own break up into spray droplets of
    -- the same volume (a breaking jet, a splash crown). On by default.
    SprayBreakup: boolean
    -- Little liquid (an Emit up to 6 ml, an EmitStream under 4.5 mm in radius)
    -- flies as threads that stay joined, stretch and part, instead of the
    -- solver's 7.5 mm particles. On by default.
    Threads: boolean
    -- Whether its drops cast shadows.
    CastShadows: boolean
    -- What it strikes is stained: MeshParts with StainResolution in its
    -- colour, and its pools and wall streaks (the surface layer every
    -- liquid's settled films join) dry to a residue. Off, they evaporate.
    Stains: boolean
    -- Seconds of motion a lone drop is drawn swept along (fast drops streak),
    -- and the longest it is drawn, in radii.
    ShutterTime: number
    MaxStretch: number
    -- `volume` m^3 at `origin` moving at `velocity`, each particle within
    -- `spread` radians of it (a cone; 0 one blob). Returns particles added.
    function Emit(self, origin: Vector3, velocity: Vector3, volume: number, spread: number?): number
    -- A coherent jet for `duration` seconds: disks across `radius` metres
    -- poured along `velocity` at `flowRate` m^3/s (at most pi r^2 |velocity|).
    function EmitStream(self, origin: Vector3, velocity: Vector3, radius: number, flowRate: number, duration: number): ()
    -- `volume` m^3 of spray: droplets `minDiameter`..`maxDiameter` metres
    -- across (0.3-3 mm by default) within `spread` radians of `velocity`.
    -- They fly with air drag, merge when they meet, join the liquid they
    -- fall into and stain what they strike (firing Impacted). Returns
    -- droplets added (at most 32768 a call).
    function EmitSpray(self, origin: Vector3, velocity: Vector3, volume: number, spread: number?, minDiameter: number?, maxDiameter: number?): number
    -- Spray droplets in flight (one to two frames late).
    function GetSprayCount(self): number
    -- `volume` m^3 thrown out at once within `spread` radians (0.4) of
    -- `velocity`: ligaments that stretch, part and gather into drops, as
    -- liquid struck out of something does.
    function Splash(self, origin: Vector3, velocity: Vector3, volume: number, spread: number?): ()
    -- A wide thin flow, `flowRate` m^3/s for `seconds`, let out all along the
    -- line from `a` to `b`: a sheet that slides over curved surfaces, leaves
    -- them where they turn under, and falls as a curtain that narrows and tears.
    function Pour(self, a: Vector3, b: Vector3, velocity: Vector3, flowRate: number, seconds: number): ()
    -- `volume` m^3 let out on a skinned MeshPart at a skin vertex: it runs
    -- down the skin, follows the pose, leaves a trail and drips where it can
    -- go no lower. Call it every frame a wound bleeds. False: no such vertex.
    function Bleed(self, mesh: MeshPart, vertex: number, volume: number): boolean
    -- A block filling `size` at `frame`, at rest density. Returns particles added.
    function EmitBox(self, frame: PFrame, size: Vector3, velocity: Vector3?): number
    function Clear(self): ()
    -- Particles it holds (one to two frames late).
    function GetParticleCount(self): number
    -- The liquid struck something: where, the surface normal, m/s into it,
    -- m^3 that arrived, and the Part, MeshPart or Terrain struck.
    read Impacted: FluidImpactedSignal
end

-- Camera post effects: put one anywhere in the World. The first enabled one
-- of each class applies.
declare extern type BloomEffect extends YorkInstance with
    Enabled: boolean
    -- 0..1 of the image that is glow.
    Intensity: number
    -- 0..1: how wide the glow spreads.
    Size: number
end

-- Exposure that adapts like an eye: bright skies darken, shade opens up.
declare extern type ExposureEffect extends YorkInstance with
    Enabled: boolean
    AutoExposure: boolean
    -- Stops added on top (+1 doubles the brightness).
    Compensation: number
    AdaptationSpeed: number
end

-- Shafts of sunlight through gaps in leaves, grass and clouds.
declare extern type SunRaysEffect extends YorkInstance with
    Enabled: boolean
    Intensity: number
    -- 0..1: how far across the screen the shafts reach.
    Spread: number
end

-- Lens focus: sharp around FocusDistance, blurred in front and behind.
-- FarIntensity alone softens a whole distant landscape.
declare extern type DepthOfFieldEffect extends YorkInstance with
    Enabled: boolean
    -- Focus on what the centre of the screen shows, easing like a camera's
    -- autofocus; FocusDistance is then ignored.
    AutoFocus: boolean
    FocusDistance: number
    InFocusRadius: number
    NearIntensity: number
    FarIntensity: number
    -- Largest blur, as a fraction of the screen height (0..0.05).
    MaxBlur: number
end

-- Nearby geometry darkening the sky light: creases, grass bases, under ledges.
declare extern type AmbientOcclusionEffect extends YorkInstance with
    Enabled: boolean
    -- 0..2: how dark fully enclosed places get.
    Intensity: number
    -- Metres searched around each point for occluders.
    Radius: number
end

-- Camera motion blur.
declare extern type MotionBlurEffect extends YorkInstance with
    Enabled: boolean
    -- Fraction of the frame the shutter is open (0.5 = 180 degrees).
    Shutter: number
end

-- The look of film: highlights that fade to white instead of clipping in
-- colour, a grade, and grain.
declare extern type FilmEffect extends YorkInstance with
    Enabled: boolean
    -- 0..1: how much of the film curve and grade replaces the plain one.
    Strength: number
    Contrast: number
    Saturation: number
    -- -1..1: cold to warm lights, against the opposite in the shadows.
    Warmth: number
    -- 0..1
    Grain: number
end

declare extern type Sound extends YorkInstance with
    -- Asset ID of the audio file (the UUID in its .yorkasset sidecar).
    -- Changing it stops playback.
    SoundAsset: string
    -- 0..10.
    Volume: number
    -- Playback speed, 0.1..8.
    Pitch: number
    Looped: boolean
    -- Named bus whose volume scales this sound; "" for none.
    Group: string
    -- Meters. Full volume inside Min, silent from Max. Only for a Sound under
    -- a positional instance (a Part); anywhere else it plays 2D.
    RollOffMinDistance: number
    RollOffMaxDistance: number
    -- Whether the pitch follows RunService:SetTimeScale. Turn off for music.
    AffectedByTimeScale: boolean
    -- Starts when the game runs.
    Autoplay: boolean
    -- Seconds from the start; 0 while stopped.
    TimePosition: number
    -- Seconds; 0 when not known (not loaded yet, or a long streamed ogg).
    read TimeLength: number
    read Playing: boolean
    read Paused: boolean
    -- Fires when a non looping sound reaches its end; not on Stop, Destroy or
    -- when the voice limit cut the sound.
    read Ended: Signal
    -- Stopped: starts at TimePosition. Paused: resumes. Playing: no-op.
    function Play(self): ()
    function Resume(self): ()
    function Pause(self): ()
    function Stop(self): ()
end

export type PlayOneShotOptions = {
    -- World position; omit for a 2D sound.
    Position: Vector3?,
    -- 0..10, default 1.
    Volume: number?,
    -- Playback speed 0.1..8, default 1.
    Pitch: number?,
    -- Meters, default 4 and 80.
    RollOffMinDistance: number?,
    RollOffMaxDistance: number?,
    -- Named bus; default none.
    Group: string?,
    -- Pitch follows RunService:SetTimeScale, default true.
    AffectedByTimeScale: boolean?,
}

-- Assets are referred to by asset ID (the UUID in the .yorkasset sidecar).
declare extern type AudioService with
    -- Fire and forget. False when it was not started: unknown or broken asset,
    -- out of earshot, or the voice limit with everything playing louder.
    function PlayOneShot(self, asset: string, options: PlayOneShotOptions?): boolean
    -- Decodes now instead of on first play. False if the asset cannot be loaded.
    function Preload(self, asset: string): boolean
    -- 0..1.
    function SetMasterVolume(self, volume: number): ()
    function GetMasterVolume(self): number
    -- Groups exist once named; 0..10, default 1.
    function SetGroupVolume(self, group: string, volume: number): ()
    function GetGroupVolume(self, group: string): number
    -- Listen from a Part or Camera; nil goes back to the current camera.
    function SetListener(self, listener: YorkInstance?): ()
    function StopAll(self): ()
    -- 1..128, default 48.
    function SetMaxVoices(self, count: number): ()
    function GetMaxVoices(self): number
    function GetActiveVoices(self): number
    -- False when running without an output device (headless); sound is then
    -- tracked but not heard.
    function IsDeviceAvailable(self): boolean
end

declare extern type Part extends PositionalInstance with
    -- A capsule runs along local Y; its Size is (diameter, cylindrical segment
    -- length, diameter), with the round caps extending beyond the segment.
    Size: Vector3
    Shape: "Box" | "Cylinder" | "Ball" | "Capsule"
    -- Tints the part's material; white (the default) leaves it unchanged.
    Color: Color3
    -- Surface material by name ("" = plain). Built-in procedural names:
    -- Plastic, SmoothPlastic, Wood, Concrete, Asphalt, Metal, CorrodedMetal,
    -- Brick, Cobblestone, Sand, Rock, Slate, Marble, Grass, Fabric, Leather,
    -- Glass, Ice, Skin, WetConcrete, WetAsphalt, Puddle, NeonCyan,
    -- NeonMagenta, NeonWarm. When the photographic PBR set is installed
    -- (tools/fetch_assets.py), its names also work and win over a procedural
    -- name that matches: Dirt, ForestFloor, LeafLitter, ScatteredLeaves, Mud,
    -- Gravel, Sand, Grass, GrassDry, Moss, Snow, RockMossy, RockCliff, Bark,
    -- BarkDark, Concrete, ConcreteWorn, Asphalt, Road, RoadPatched, Brick,
    -- BrickOld, Cobblestone, PavingStones, Metal, Rust, CorrugatedSteel,
    -- MetalPlates, RoofTiles, WoodPlanks, WoodFloor, WoodFloorDark, Wood,
    -- Fabric, Carpet, Leather, Wallpaper, Plaster, PaintedPlaster, Marble,
    -- Tiles, TilesKitchen. A photographic material loads on first use.
    Material: string
    RoughnessOverride: number -- -1 uses the material; otherwise 0..1
    Velocity: Vector3
    AngularVelocity: Vector3
    -- Surface friction (default 0.5). A contact uses the geometric mean of
    -- both surfaces' values.
    Friction: number
    -- Parts sharing the same non-zero CollisionGroup never collide with one
    -- another (one figure's own parts, free to overlap); 0 collides normally.
    CollisionGroup: number
    -- Category/mask bits: two parts collide only if each one's category is in
    -- the other's mask (defaults 1 and all bits). Within one CollisionGroup
    -- that test applies only when both parts set SelfCollide; otherwise the
    -- group blocks them outright. Gives a figure selective self-collision.
    -- Parts of two different groups that both set SelfCollide always collide:
    -- their bits describe each figure's own bones, not other figures.
    CollisionCategory: number
    CollisionMask: number
    SelfCollide: boolean
    CanCollide: boolean
    -- Whether liquid collides with this part. Off for the bone shapes of a
    -- rig whose skinned MeshParts are the surface the liquid should meet.
    FluidCollide: boolean
    BodyMode: BodyMode
    -- Kinematic parts: move to a world PFrame by the next physics step with
    -- the velocity that motion implies, so what it moves into is pushed.
    -- Assigning PFrame instead teleports it with no velocity.
    -- `ticks` (1): how many physics steps to take over it, at one speed.
    function MoveKinematic(self, target: PFrame, ticks: number?): ()
    function ApplyImpulse(self, impulse: Vector3, worldPoint: Vector3?): ()
    function ApplyForce(self, force: Vector3, worldPoint: Vector3?): ()
    -- The collider becomes the convex hull of these points (local to the part); nil restores the shape's own.
    function SetHull(self, points: { Vector3 }?): ()
    function SetMass(self, mass: number): ()
    function SetDamping(self, linear: number, angular: number): ()
    function SetContinuousCollision(self, enabled: boolean): ()
end

declare extern type Attachment extends PositionalInstance with
end

-- A model mesh. One with a skin (rigged in Blender, exported as glTF)
-- deforms with its joints; an Animator under the same rig poses them.
-- One cell of a wound sheet on the skin round a vertex.
export type Wound = {
    Vertex: number, -- GetClosestSkinVertex
    Width: number, -- m
    Height: number?, -- m (default Width)
    Down: Vector3?, -- GetRestDirection; where the cell's bottom edge points
    Angle: number?, -- rad, turned about the surface after that
    Shift: number?, -- m its middle lies down from the vertex
    Cell: { number }?, -- x, y, width, height on the sheet, 0..1 (default all of it)
    Amount: number?, -- 0..1
    Wetness: number?, -- 0..1, how much its glossy parts glisten
    Relief: number?, -- m of height the sheet's full range stands for (within 8 mm each way)
    Primitive: number?, -- kept to this primitive; default whatever it reaches
}
-- Two image assets of one size. Filter: the light the skin still returns
-- (alpha: height, half is flat). Flesh: what covers it, premultiplied (alpha:
-- gloss). Resolution: texels of the part's map, one or one per primitive
-- (default 2048). No Wounds: only loads the images.
export type WoundSheet = { Filter: string, Flesh: string, Resolution: (number | { number })?, Wounds: { Wound }? }

declare extern type MeshPart extends PositionalInstance with
    Size: Vector3
    Color: Color3
    CanCollide: boolean
    FluidCollide: boolean
    BodyMode: BodyMode
    RoughnessOverride: number
    -- Stable project asset ID (.yorkasset sidecar). Assign to swap the mesh.
    MeshAsset: string
    read IsSkinned: boolean
    function GetJointNames(self): { string }
    -- Joint frame local to its parent joint, for the current pose.
    function GetJointPFrame(self, joint: string): PFrame
    -- Joint frame in the World: attach a weapon or effect to a hand.
    function GetJointWorldPFrame(self, joint: string): PFrame
    -- A stable vertex index and its deformed world-space position and normal.
    function GetClosestSkinVertex(self, point: Vector3): number?
    function GetSkinVertexWorldPFrame(self, vertex: number): PFrame
    -- Worn on a body (another skinned MeshPart): takes its pose every frame,
    -- joint by joint by name; nil stops. Parent it to the body as well, so it
    -- goes where the body goes.
    function WearOn(self, body: MeshPart?): ()
    -- Names of the shapes the mesh can be blended toward (glTF morph targets).
    function GetMorphNames(self): { string }
    -- Gives this part a shape of its own: each named morph at its weight, the
    -- rest at 0, nil the mesh as made. Names it has not got are ignored, so
    -- one table fits a body and all its clothes. Colliders (GetBoneHull),
    -- wounds and HideUnder follow the new shape; do it before them, as hidden
    -- skin, cloth, wounds and hand curls start over. For building a character,
    -- not for every frame.
    function SetMorphs(self, weights: { [string]: number }?): ()
    -- The points whose convex hull is the skin a joint carries (the bind-pose vertices it moves by
    -- at least minWeight, default 0.5), in the joint's own frame: a collider the shape of the mesh.
    function GetBoneHull(self, joint: string, minWeight: number?): { Vector3 }
    -- Lays a stain into the part's own stain texture (painted through its
    -- first UV set, so skin, garments and props all take it): a soft,
    -- irregular patch `radius` metres around a world point, of albedo `color`,
    -- adding `amount` (0..1, default 1) coverage and `wetness` (0..1,
    -- default 1). Wet stains glisten, spread through absorbent surfaces and
    -- dry. It stays where it landed as the part moves and deforms.
    -- `residue` (0..1, default 1) is how much of its coverage is left once
    -- dry (water 0: it fades away), `clot` (0..1, default 0) how much it
    -- darkens and browns while drying (blood), `dryRate` (per second,
    -- default 0.09) how fast it dries.
    function Stain(self, point: Vector3, radius: number, color: Color3, amount: number?, wetness: number?, residue: number?, clot: number?, dryRate: number?): ()
    -- Wipes every stain on the part.
    function ClearStains(self): ()
    -- Lays images on the skin (bruises, cuts, bullet holes), replacing every
    -- one laid before; nil clears them. They multiply into and cover the
    -- surface, bend its normals, keep still through every pose, and neither
    -- dry nor spread (that is Stain, drawn over them). Skinned meshes only.
    function SetWounds(self, sheet: WoundSheet?): ()
    -- Which primitive (material) of the mesh a skin vertex is on, from 1.
    function GetSkinVertexPrimitive(self, vertex: number): number
    -- Whether a garment covers a skin vertex (HideUnder).
    function IsSkinVertexHidden(self, vertex: number): boolean
    -- A World direction as the resting mesh has it at a skin vertex: what a
    -- wound's Down wants, to hang the way gravity pulled when it was dealt.
    function GetRestDirection(self, vertex: number, direction: Vector3): Vector3
    -- Edge of the stain texture in texels (512 skinned, 256 otherwise by
    -- default); 0 turns stains off.
    StainResolution: number
    -- 0..1: how far wetness spreads through the surface and how dark it
    -- turns soaked (0.5 for cloth, 0.15 otherwise by default).
    StainAbsorbency: number
    -- Hides this skin wherever a garment (a skinned MeshPart on the same
    -- skeleton) covers it, within `reach` metres outside it (default 0.05),
    -- so it never shows through the clothes. Returns the vertices hidden.
    function HideUnder(self, garment: MeshPart, reach: number?): number
    -- Shows the skin a garment hid again (every garment's when nil).
    function ShowHidden(self, garment: MeshPart?): ()
    -- Moves a garment as cloth within the max distance its mesh authors per
    -- vertex (TEXCOORD_1.x metres; 0 = pinned to the bones), never inside
    -- its skinned surface. False when the mesh authors none. Settings:
    -- MaxDistanceScale, Gravity, Damping, Inertia, Shape, Stretch, Compression, Iterations,
    -- Backstop (1: never inside its own skinned surface; 0 for hair),
    -- BodyMargin (above 0: kept so many metres outside the body it is worn on, see WearOn),
    -- Strands (1 for hair: it hangs by its own length from where it is held, and only
    -- keeps its shape close to there).
    function EnableCloth(self, settings: { [string]: number }?): boolean
    function SetClothSettings(self, settings: { [string]: number }): ()
    -- The ground its cloth comes to rest on: a plane through `point` in the World, level
    -- unless given a normal. nil takes it away.
    function SetClothFloor(self, point: Vector3?, normal: Vector3?): ()
    function DisableCloth(self): ()
    -- Snaps the cloth back onto the skinned pose (after a teleport).
    function ResetCloth(self): ()
    read ClothParticles: number
    -- Mean (X) and largest (Y) distance in metres the free cloth sits from
    -- its skinned pose after the last step.
    read ClothMotion: Vector3
    -- Curl a hand whose bind-space joint Y runs from wrist to fingers; direction is -1 or 1.
    function SetHandCurl(self, joint: string, amount: number, direction: number?): ()
    -- Poses one joint (procedural aim, IK). An Animator driving the same
    -- joint writes over it on its next update.
    function SetJointPFrame(self, joint: string, frame: PFrame): ()
    function ResetPose(self): ()
end

-- One playback of an animation clip on an Animator.
declare extern type AnimationTrack with
    read Name: string
    -- Seconds.
    read Length: number
    read IsPlaying: boolean
    TimePosition: number
    read Speed: number
    -- The weight blending uses now (fades included) and where it is heading.
    read WeightCurrent: number
    read WeightTarget: number
    Looped: boolean
    -- Enum.AnimationPriority. Higher priorities take their weight first.
    Priority: EnumItem
    -- Fades in over fadeTime seconds (default 0.1). Restarts a stopped track.
    function Play(self, fadeTime: number?, weight: number?, speed: number?): ()
    function Stop(self, fadeTime: number?): ()
    function AdjustWeight(self, weight: number, fadeTime: number?): ()
    function AdjustSpeed(self, speed: number): ()
    -- Per-joint mask for layering (a wave over walking): this track's weight
    -- on a joint is its weight times the mask (0..1; unlisted joints use the
    -- default, 1 unless SetJointWeights gave one). What it leaves falls
    -- through to lower priorities and the base pose.
    function SetJointWeight(self, joint: string, weight: number): ()
    function SetJointWeights(self, weights: { [string]: number }, default: number?): ()
    function GetJointWeight(self, joint: string): number
    -- Stop() or the end of a non-looped clip.
    read Stopped: Signal
    read DidLoop: Signal
    -- Fully faded out after stopping.
    read Ended: Signal
end

-- Plays animation clips onto the Instance it is parented to. Clip targets
-- are matched by name: skinned MeshPart joints, MotorConstraints (driven by
-- the clip's rotation away from its rest pose), and otherwise positional
-- Instances such as Parts and Cameras (whose FieldOfView can animate too).
declare extern type Animator extends YorkInstance with
    -- From the clips' model space to the rig's, for motors. Blender rigs
    -- facing -Y export facing +Z; a rig facing -Z wants a half turn about Y.
    ClipRotation: Quaternion
    -- "<asset id>" for the first/only clip in a glTF or authored .yorkanim
    -- asset, "<asset id>#<clip name>" (or "#<index>") for another glTF clip.
    function LoadAnimation(self, clip: string, name: string?): AnimationTrack
    function GetPlayingAnimationTracks(self): { AnimationTrack }
    function StopAll(self, fadeTime: number?): ()
    -- What the last update wrote for a target (joint or Instance local frame,
    -- motor target), or nil when nothing animates it. Blend it into your own
    -- motor control.
    function GetJointPFrame(self, target: string): PFrame?
end

-- Motion matching on the skinned MeshPart it is parented to. Each frame it
-- plays a .yorkmotion database forward and periodically jumps to the frame
-- that best fits the current pose and the trajectory you set, hiding every
-- jump with an inertialized blend. It poses the mesh before any Animator, so
-- Animator tracks layer over it. The MeshPart's PFrame is the character root:
-- move it yourself and read RootVelocity for what the motion wants.
declare extern type MotionMatcher extends YorkInstance with
    Enabled: boolean
    -- Seconds between searches (default 0.1).
    SearchInterval: number
    -- Half-life of a transition's blend, seconds (default 0.1).
    BlendHalfLife: number
    -- Database playback rate, 0..4 (default 1).
    PlaybackSpeed: number
    -- Read-only.
    Database: string
    RootVelocity: Vector3
    RootYawRate: number
    CurrentRange: string
    CurrentFrame: number
    -- Reads the active range tag; set it with SetRangeTag.
    RangeTag: string
    RangeFinished: boolean
    -- Bit 1: left foot planted, bit 2: right foot planted.
    Contacts: number
    LastCost: number
    Transitions: number
    BoundJointCount: number
    -- Seconds ahead of each trajectory point SetTrajectory expects.
    TrajectoryTimes: { number }
    -- Only search ranges named "tag/...". "" searches every range.
    -- Searches only ranges named `tag` or `tag/...`; a tag ending in `*` is a
    -- raw name prefix ("loco/Neutral_ID*" covers loco/Neutral_ID and its _M).
    function SetRangeTag(self, tag: string): ()
    -- Lock to one named range and play it once without searching.
    -- `startFrame`: frames into the range to begin at (default 0).
    -- `blend`: ease over from the current pose (inertialized) instead of cutting.
    function PlayRange(self, name: string, startFrame: number?, blend: boolean?): ()
    function ClearRangeLock(self): ()
    function LoadDatabase(self, assetId: string): ()
    -- Desired future positions and facing directions in the MeshPart's local
    -- space (x, z used), one per TrajectoryTimes entry.
    function SetTrajectory(self, positions: { Vector3 }, directions: { Vector3 }): ()
    function RequestSearch(self): ()
    -- Jump to a database frame (default 0) with no blend.
    function Reset(self, frame: number?): ()
end

declare extern type Constraint extends YorkInstance with
    AttachmentA: Attachment?
    AttachmentB: Attachment?
    Enabled: boolean
    CollideConnected: boolean
    read Broken: Signal
    function SetBreakThresholds(self, force: number, torque: number): ()
end

declare extern type WeldConstraint extends Constraint with
end

declare extern type BallSocketConstraint extends Constraint with
    function SetLimits(self, enabled: boolean, maxSwing: number, lowerTwist: number, upperTwist: number): ()
end

declare extern type HingeConstraint extends Constraint with
    function SetLimits(self, enabled: boolean, lower: number, upper: number): ()
    function SetMotor(self, enabled: boolean, speed: number, maxTorque: number): ()
end

declare extern type PrismaticConstraint extends Constraint with
    function SetLimits(self, enabled: boolean, lower: number, upper: number): ()
    function SetMotor(self, enabled: boolean, speed: number, maxForce: number): ()
end

declare extern type SpringConstraint extends Constraint with
    function SetSpring(self, restLength: number, stiffness: number, damping: number, maxForce: number): ()
end

declare extern type MotorConstraint extends Constraint with
    function SetLimits(self, maxForce: number, maxTorque: number): ()
    function SetResponse(self, stiffness: number, damping: number): ()
    function SetTarget(self, target: PFrame): ()
    function SetWorldRotation(self, rotation: Quaternion): ()
end

-- ---- in-game UI -------------------------------------------------------------
-- 2D UI lives in ScreenGuis anywhere under game.World. Sizes and positions are
-- UDim2s: a fraction of the parent plus pixels. AbsolutePosition/AbsoluteSize
-- are filled by the layout pass after each frame's Heartbeat, so they trail a
-- property change by one frame. Enums are strings.

export type Vector2 = vector
export type AutomaticSize = "None" | "X" | "Y" | "XY"
export type TextXAlignment = "Left" | "Center" | "Right"
export type TextYAlignment = "Top" | "Center" | "Bottom"
export type ScaleType = "Stretch" | "Slice" | "Fit" | "Crop"
export type FillDirection = "Horizontal" | "Vertical"
export type HorizontalAlignment = "Left" | "Center" | "Right"
export type VerticalAlignment = "Top" | "Center" | "Bottom"
export type SortOrder = "LayoutOrder" | "Name"

declare extern type UDim with
    read Scale: number
    read Offset: number
end

declare extern type UDim2 with
    read X: UDim
    read Y: UDim
end

-- Pointer events carry the pointer position in UI pixels.
declare extern type PointerSignal with
    function Connect(self, callback: (number, number) -> ()): Connection
end

declare extern type FocusLostSignal with
    function Connect(self, callback: (boolean) -> ()): Connection
end

declare extern type ScreenGui extends YorkInstance with
    Enabled: boolean
    -- Higher draws on top.
    DisplayOrder: number
    -- False keeps the screen through a scene change (a loading screen can cover one).
    ResetOnLoad: boolean
end

declare extern type GuiObject extends YorkInstance with
    Position: UDim2
    Size: UDim2
    -- 0..1 of the object's own size that Position refers to.
    AnchorPoint: Vector2
    Visible: boolean
    ZIndex: number
    -- Degrees clockwise about the centre; turns this object's own drawing only.
    Rotation: number
    LayoutOrder: number
    ClipsDescendants: boolean
    -- Takes part in hit testing (buttons, text boxes and scrolling frames are active by default).
    Active: boolean
    -- False: no events, matches :disabled in a StyleSheet.
    Interactable: boolean
    AutomaticSize: AutomaticSize
    BackgroundColor3: Color3
    BackgroundTransparency: number
    -- Multiplies the alpha of the object and everything below it.
    Opacity: number
    -- Space-separated StyleSheet class names.
    ClassNames: string
    read AbsolutePosition: Vector2
    read AbsoluteSize: Vector2
    -- A left click (or Enter/Space while focused) on a button.
    read Activated: Signal
    read MouseButton1Click: Signal
    read MouseButton2Click: Signal
    read MouseEnter: PointerSignal
    read MouseLeave: PointerSignal
    read MouseMoved: PointerSignal
    read MouseButton1Down: PointerSignal
    read MouseButton1Up: PointerSignal
    read MouseButton2Down: PointerSignal
    read MouseButton2Up: PointerSignal
end

declare extern type Frame extends GuiObject with
end

declare extern type TextGuiObject extends GuiObject with
    Text: string
    TextColor3: Color3
    TextTransparency: number
    TextSize: number
    -- A registered font name or a font asset ID.
    Font: string
    TextWrapped: boolean
    TextScaled: boolean
    TextXAlignment: TextXAlignment
    TextYAlignment: TextYAlignment
    read TextBounds: Vector2
    read TextChanged: Signal
end

declare extern type TextLabel extends TextGuiObject with
end

declare extern type TextButton extends TextGuiObject with
end

declare extern type TextBox extends TextGuiObject with
    PlaceholderText: string
    ClearTextOnFocus: boolean
    read Focused: Signal
    -- true when Enter submitted the text, false when focus moved away or Escape.
    read FocusLost: FocusLostSignal
end

declare extern type ImageGuiObject extends GuiObject with
    -- Image asset ID; empty draws no image.
    Image: string
    ImageColor3: Color3
    ImageTransparency: number
    ScaleType: ScaleType
end

declare extern type ImageLabel extends ImageGuiObject with
end

declare extern type ImageButton extends ImageGuiObject with
end

declare extern type ScrollingFrame extends GuiObject with
    CanvasSize: UDim2
    CanvasPosition: Vector2
    read AbsoluteCanvasSize: Vector2
    ScrollingEnabled: boolean
    ScrollBarThickness: number
end

-- Rounds the parent's corners; Scale is a fraction of its shorter side.
declare extern type UICorner extends YorkInstance with
    CornerRadius: UDim
end

-- A border inside the parent's outline.
declare extern type UIStroke extends YorkInstance with
    Enabled: boolean
    Thickness: number
    Color: Color3
    Transparency: number
end

declare extern type UIPadding extends YorkInstance with
    PaddingLeft: UDim
    PaddingRight: UDim
    PaddingTop: UDim
    PaddingBottom: UDim
end

-- Stacks the parent's children along one axis.
declare extern type UIListLayout extends YorkInstance with
    FillDirection: FillDirection
    Padding: UDim
    HorizontalAlignment: HorizontalAlignment
    VerticalAlignment: VerticalAlignment
    SortOrder: SortOrder
end

declare extern type UIGridLayout extends YorkInstance with
    CellSize: UDim2
    CellPadding: UDim2
    FillDirection: FillDirection
    HorizontalAlignment: HorizontalAlignment
    VerticalAlignment: VerticalAlignment
    SortOrder: SortOrder
end

-- Clamps the parent's size in pixels; a zero MaxSize axis means no maximum.
declare extern type UISizeConstraint extends YorkInstance with
    MinSize: Vector2
    MaxSize: Vector2
end

declare extern type UIAspectRatioConstraint extends YorkInstance with
    AspectRatio: number
    AspectType: "FitWithinMaxSize" | "ScaleWithParentSize"
    DominantAxis: "Width" | "Height"
end

declare extern type UiService with
    -- The drawing surface in UI pixels (the window, or the editor viewport).
    function GetSurfaceSize(self): Vector2
    -- The pointer is over an active UI object; game clicks are held back then.
    function IsPointerOverUi(self): boolean
    function IsTextBoxFocused(self): boolean
end

-- Replaces the World at the end of the frame with a saved scenes/<name>.yorkscene.
-- The request errors immediately if the name is invalid or the scene is missing.
declare extern type SceneService with
    function LoadScene(self, name: string): ()
end

declare extern type RunService with
    read PreSimulation: StepSignal
    read PostSimulation: StepSignal
    read Heartbeat: StepSignal
    -- After every Animator has posed this frame and before it is rendered.
    -- Use it for foot IK and other final-pose corrections; writes made in
    -- Heartbeat are overwritten by the AnimationSystem's update.
    read PreRender: StepSignal
    -- Game speed: simulated seconds per real second (1 is real time, 0.5 half
    -- speed). PreSimulation still receives the fixed step; Heartbeat real time.
    function SetTimeScale(self, scale: number): ()
    function GetTimeScale(self): number
end

declare Vector3: { read new: (x: number, y: number, z: number) -> Vector3 }
declare Quaternion: {
    read new: (w: number, x: number, y: number, z: number) -> Quaternion,
    read fromEuler: (yaw: number, pitch: number, roll: number) -> Quaternion,
    read fromAxisAngle: (axis: Vector3, angle: number) -> Quaternion,
    read alignY: (direction: Vector3) -> Quaternion,
    read mul: (a: Quaternion, b: Quaternion) -> Quaternion,
    read conjugate: (q: Quaternion) -> Quaternion,
    read normalize: (q: Quaternion) -> Quaternion,
    read rotate: (q: Quaternion, v: Vector3) -> Vector3,
    read dot: (a: Quaternion, b: Quaternion) -> number,
    read log: (q: Quaternion) -> Vector3,
    read lookAt: (forward: Vector3, up: Vector3) -> Quaternion,
}
declare PFrame: { read new: (position: Vector3?, rotation: Quaternion?) -> PFrame }
declare Color3: { read new: (r: number, g: number, b: number) -> Color3 }
declare UDim: { read new: (scale: number, offset: number) -> UDim }
declare UDim2: {
    read new: (xScale: number, xOffset: number, yScale: number, yOffset: number) -> UDim2,
    read fromScale: (x: number, y: number) -> UDim2,
    read fromOffset: (x: number, y: number) -> UDim2,
}
-- A native vector with Z = 0.
declare Vector2: { read new: (x: number?, y: number?) -> Vector2 }

declare task: {
    read spawn: (callback: (...any) -> (...any), ...any) -> (),
    read defer: (callback: (...any) -> (...any), ...any) -> (),
    read delay: (duration: number, callback: (...any) -> (...any), ...any) -> (),
    read wait: (duration: number?) -> number,
    read cancel: (thread: any) -> (),
    read synchronize: () -> (),
    read desynchronize: () -> (),
}

declare Enum: {
    read KeyCode: {
        [string]: EnumItem,
        read A: EnumItem, read B: EnumItem, read C: EnumItem, read D: EnumItem,
        read E: EnumItem, read F: EnumItem, read G: EnumItem, read H: EnumItem,
        read I: EnumItem, read J: EnumItem, read K: EnumItem, read L: EnumItem,
        read M: EnumItem, read N: EnumItem, read O: EnumItem, read P: EnumItem,
        read Q: EnumItem, read R: EnumItem, read S: EnumItem, read T: EnumItem,
        read U: EnumItem, read V: EnumItem, read W: EnumItem, read X: EnumItem,
        read Y: EnumItem, read Z: EnumItem,
        read Zero: EnumItem, read One: EnumItem, read Two: EnumItem,
        read Three: EnumItem, read Four: EnumItem, read Five: EnumItem,
        read Six: EnumItem, read Seven: EnumItem, read Eight: EnumItem,
        read Nine: EnumItem,
        read Space: EnumItem, read Quote: EnumItem, read Comma: EnumItem,
        read Minus: EnumItem, read Period: EnumItem, read Slash: EnumItem,
        read Semicolon: EnumItem, read Equals: EnumItem,
        read LeftBracket: EnumItem, read BackSlash: EnumItem,
        read RightBracket: EnumItem, read GraveAccent: EnumItem,
        read Escape: EnumItem, read Return: EnumItem, read Backspace: EnumItem,
        read Tab: EnumItem, read CapsLock: EnumItem,
        read LeftShift: EnumItem, read LeftControl: EnumItem, read LeftAlt: EnumItem,
        read LeftMeta: EnumItem, read RightShift: EnumItem, read RightControl: EnumItem,
        read RightAlt: EnumItem, read RightMeta: EnumItem, read Menu: EnumItem,
        read Insert: EnumItem, read Home: EnumItem, read PageUp: EnumItem,
        read Delete: EnumItem, read End: EnumItem, read PageDown: EnumItem,
        read Right: EnumItem, read Left: EnumItem, read Down: EnumItem, read Up: EnumItem,
        read NumLock: EnumItem, read ScrollLock: EnumItem,
        read PrintScreen: EnumItem, read Pause: EnumItem,
        read F1: EnumItem, read F2: EnumItem, read F3: EnumItem, read F4: EnumItem,
        read F5: EnumItem, read F6: EnumItem, read F7: EnumItem, read F8: EnumItem,
        read F9: EnumItem, read F10: EnumItem, read F11: EnumItem, read F12: EnumItem,
        read Keypad0: EnumItem, read Keypad1: EnumItem, read Keypad2: EnumItem,
        read Keypad3: EnumItem, read Keypad4: EnumItem, read Keypad5: EnumItem,
        read Keypad6: EnumItem, read Keypad7: EnumItem, read Keypad8: EnumItem,
        read Keypad9: EnumItem,
        read KeypadDivide: EnumItem, read KeypadMultiply: EnumItem,
        read KeypadMinus: EnumItem, read KeypadPlus: EnumItem,
        read KeypadEnter: EnumItem, read KeypadPeriod: EnumItem,
        read KeypadEquals: EnumItem,
        read ButtonA: EnumItem, read ButtonB: EnumItem, read ButtonX: EnumItem,
        read ButtonY: EnumItem, read ButtonL1: EnumItem, read ButtonR1: EnumItem,
        read ButtonL2: EnumItem, read ButtonR2: EnumItem,
        read ButtonLeftStick: EnumItem, read ButtonRightStick: EnumItem,
        read ButtonStart: EnumItem, read ButtonSelect: EnumItem,
        read ButtonDpadUp: EnumItem, read ButtonDpadDown: EnumItem,
        read ButtonDpadLeft: EnumItem, read ButtonDpadRight: EnumItem,
        read MouseButton1: EnumItem, read MouseButton2: EnumItem, read MouseButton3: EnumItem,
        read MouseButton4: EnumItem, read MouseButton5: EnumItem,
    },
    read InputActionState: {
        read Pressed: EnumItem,
        read Released: EnumItem,
        read Tapped: EnumItem,
        read DirectionChanged: EnumItem,
    },
    read MouseBehavior: {
        read Default: EnumItem,
        read LockCenter: EnumItem,
        read LockCurrentPosition: EnumItem,
    },
    read AnimationPriority: {
        read Core: EnumItem,
        read Idle: EnumItem,
        read Movement: EnumItem,
        read Action: EnumItem,
        read Action2: EnumItem,
        read Action3: EnumItem,
        read Action4: EnumItem,
    },
    read GamepadAxis: {
        read LeftX: EnumItem,
        read LeftY: EnumItem,
        read RightX: EnumItem,
        read RightY: EnumItem,
        read LeftTrigger: EnumItem,
        read RightTrigger: EnumItem,
    },
}

type InstanceClasses = {
    Instance: YorkInstance,
    Folder: YorkInstance,
    Model: Model,
    Part: Part,
    Attachment: Attachment,
    WeldConstraint: WeldConstraint,
    BallSocketConstraint: BallSocketConstraint,
    HingeConstraint: HingeConstraint,
    PrismaticConstraint: PrismaticConstraint,
    SpringConstraint: SpringConstraint,
    MotorConstraint: MotorConstraint,
    Light: Light,
    Sound: Sound,
    Vignette: Vignette,
    Animator: Animator,
    MotionMatcher: MotionMatcher,
    Terrain: Terrain,
    Forest: Forest,
    Grass: Grass,
    Fluid: Fluid,
    ParticleEmitter: ParticleEmitter,
    FluidMaterial: FluidMaterial,
    WaterBody: WaterBody,
    BloomEffect: BloomEffect,
    ExposureEffect: ExposureEffect,
    SunRaysEffect: SunRaysEffect,
    DepthOfFieldEffect: DepthOfFieldEffect,
    MotionBlurEffect: MotionBlurEffect,
    FilmEffect: FilmEffect,
    AmbientOcclusionEffect: AmbientOcclusionEffect,
    ScreenGui: ScreenGui,
    Frame: Frame,
    TextLabel: TextLabel,
    TextButton: TextButton,
    TextBox: TextBox,
    ImageLabel: ImageLabel,
    ImageButton: ImageButton,
    ScrollingFrame: ScrollingFrame,
    UICorner: UICorner,
    UIStroke: UIStroke,
    UIPadding: UIPadding,
    UIListLayout: UIListLayout,
    UIGridLayout: UIGridLayout,
    UISizeConstraint: UISizeConstraint,
    UIAspectRatioConstraint: UIAspectRatioConstraint,
}
declare Instance: { read new: <T>(className: keyof<InstanceClasses> & T) -> index<InstanceClasses, T> }
declare game: {
    read World: World,
    read Camera: Camera?,
    read InputService: InputService?,
    read WindowService: WindowService?,
    read GraphicsService: GraphicsService?,
    read Graphics: GraphicsService?,
    read ShellService: ShellService?,
    read Loading: LoadingService?,
    read Assets: AssetService?,
    read AssetService: AssetService?,
    read LoadingService: LoadingService?,
    read Net: NetworkService?,
    read NetworkService: NetworkService?,
    read FileSystem: FileSystem?,
    read AudioService: AudioService?,
    read Audio: AudioService?,
    read UiService: UiService?,
    read SceneService: SceneService,
    read GetService: (self: any, name: string) -> any,
}
