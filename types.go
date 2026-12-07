package qui

type (
	Color uint32
	Align uint8
	Role  uint8
	Theme uint8
	// Cursor is the mouse pointer shown over a hit box. CursorAuto picks it from
	// what is under the pointer.
	Cursor uint8
	Key    uint32
	Mods   uint32
	// Gestures selects what a box recognizes. Combine GesturePanX, GesturePanY
	// and GesturePinch, and add GestureTouchOnly to ignore the mouse. Ctrl+wheel
	// pinches; with GestureWheel the plain wheel does too instead of scrolling.
	Gestures uint8
)

// Swipe is the direction of a pan released at speed.
type Swipe uint8

const (
	SwipeNone Swipe = iota
	SwipeLeft
	SwipeRight
	SwipeUp
	SwipeDown
)
