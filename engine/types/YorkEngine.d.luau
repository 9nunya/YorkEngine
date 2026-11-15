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

declare extern type RaycastResult with
    read Position: Vector3
    read Normal: Vector3
    read Distance: number
    read Instance: YorkInstance?
end

declare extern type World extends YorkInstance with
    -- The runtime owns the World: it cannot be destroyed or reparented.
    read Destroy: nil
    read Parent: nil
    Gravity: Vector3
    function Raycast(self, origin: Vector3, direction: Vector3, maxDistance: number, ignored: YorkInstance?): RaycastResult?
end

declare extern type PositionalInstance extends YorkInstance with
    Position: Vector3
    PFrame: PFrame
    read WorldPFrame: PFrame
end

declare extern type Camera extends PositionalInstance with
    FieldOfView: number
    read NearPlane: number
    read FarPlane: number
end

declare extern type Light extends PositionalInstance with
end

declare extern type Part extends PositionalInstance with
    -- A capsule runs along local Y; its Size is (diameter, cylindrical segment
    -- length, diameter), with the round caps extending beyond the segment.
    Size: Vector3
    Shape: "Box" | "Cylinder" | "Ball" | "Capsule"
    -- Tints the part's material; white (the default) leaves it unchanged.
    Color: Color3
    Velocity: Vector3
    AngularVelocity: Vector3
    BodyMode: BodyMode
    function ApplyImpulse(self, impulse: Vector3, worldPoint: Vector3?): ()
    function ApplyForce(self, force: Vector3, worldPoint: Vector3?): ()
    function SetMass(self, mass: number): ()
    function SetDamping(self, linear: number, angular: number): ()
    function SetContinuousCollision(self, enabled: boolean): ()
end

declare extern type Attachment extends PositionalInstance with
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

declare extern type RunService with
    read PreSimulation: StepSignal
    read PostSimulation: StepSignal
    read Heartbeat: StepSignal
end

declare Vector3: { read new: (x: number, y: number, z: number) -> Vector3 }
declare Quaternion: {
    read new: (w: number, x: number, y: number, z: number) -> Quaternion,
    read fromEuler: (yaw: number, pitch: number, roll: number) -> Quaternion,
    read fromAxisAngle: (axis: Vector3, angle: number) -> Quaternion,
    read alignY: (direction: Vector3) -> Quaternion,
    read mul: (a: Quaternion, b: Quaternion) -> Quaternion,
    read lookAt: (forward: Vector3, up: Vector3) -> Quaternion,
}
declare PFrame: { read new: (position: Vector3?, rotation: Quaternion?) -> PFrame }
declare Color3: { read new: (r: number, g: number, b: number) -> Color3 }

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
    Part: Part,
    Attachment: Attachment,
    WeldConstraint: WeldConstraint,
    BallSocketConstraint: BallSocketConstraint,
    HingeConstraint: HingeConstraint,
    PrismaticConstraint: PrismaticConstraint,
    SpringConstraint: SpringConstraint,
    MotorConstraint: MotorConstraint,
    Light: Light,
}
declare Instance: { read new: <T>(className: keyof<InstanceClasses> & T) -> index<InstanceClasses, T> }
declare game: {
    read World: World,
    read Camera: Camera?,
    read InputService: InputService?,
    read WindowService: WindowService?,
    read FileSystem: FileSystem?,
    read GetService: (self: any, name: string) -> any,
}
