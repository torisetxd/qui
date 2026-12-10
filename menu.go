package qui

const (
	menuRowHeight  = 32
	sheetRowHeight = 48
	menuWidth      = 224
	menuMargin     = 8
	menuBesideGap  = 4
	menuRuleHeight = 9
)

// MenuMark is the mark at the end of a menu row.
type MenuMark uint8

const (
	MarkNone MenuMark = iota
	// MarkRadio is one choice among several.
	MarkRadio
	// MarkCheck is an on/off setting.
	MarkCheck
)

// MenuItem is one row of a Menu.
type MenuItem struct {
	Label string
	// Confirm, when set, replaces Label after the first press, and the item is
	// chosen only by the second.
	Confirm string
	Danger  bool
	// Detail is a muted second line under the label, such as the value a
	// setting has now.
	Detail string
	// Mark is drawn at the end of the row, filled when Checked.
	Mark    MenuMark
	Checked bool
	// Separator draws a divider above the item.
	Separator bool
	// Items is a submenu, one level deep. A popup opens it beside the row on
	// hover, a press, Right or Enter; a sheet, or a popup with no room beside
	// it, opens it in place under a Back row.
	Items []MenuItem
}

// Menu is the state of a context menu. Keep one per menu in your app state and
// open it with Show.
type Menu struct {
	Open bool
	X, Y float32
	// Sub is the index chosen inside a submenu when Menu returns an item with
	// Items, and -1 otherwise.
	Sub int
	// Row positions are index+1, so 0 means none.
	active, hovered, confirm int
	// The row whose submenu is open, and the active and hovered rows in it.
	openSub, subActive, subHovered int
	// Latched on the first frame: 1 for a popup, 2 for a sheet.
	mode    uint8
	headerH float32
}

// Show opens the menu at x, y, usually PointerX and PointerY.
func (m *Menu) Show(x, y float32) {
	*m = Menu{Open: true, X: x, Y: y, Sub: -1}
}

var (
	menuCheckSvg = NewSvg(`<svg viewBox="0 0 24 24"><path d="M9 16.17L4.83 12l-1.42 1.41L9 19 21 7l-1.41-1.41z"/></svg>`)
	menuMoreSvg  = NewSvg(`<svg viewBox="0 0 24 24"><path d="M10 6L8.59 7.41 13.17 12l-4.58 4.59L10 18l6-6z"/></svg>`)
	menuBackSvg  = NewSvg(`<svg viewBox="0 0 24 24"><path d="M15.41 7.41L14 6l-6 6 6 6 1.41-1.41L10.83 12z"/></svg>`)
)

// Menu draws an open menu and returns the index of the chosen item, or -1. It
// closes itself on a choice, a press outside it and Escape (Back on Android).
// The arrow keys, Home and End move through the items, Enter and Space choose,
// Right opens a submenu and Left leaves it, and focus returns to where it was
// when the menu closes. A choice inside a submenu returns its item's index and
// sets Sub. Opened by touch on a narrow window, it shows as a Sheet with taller
// rows. Panel restyles the menu; without a Class, unset fields get the
// defaults.
func (u *Ui) Menu(m *Menu, items []MenuItem, panel ...Style) int {
	return u.MenuWithHeader(m, items, nil, panel...)
}

// MenuWithHeader is Menu with header drawn above the rows, such as a row of
// quick actions. A nil header draws nothing.
func (u *Ui) MenuWithHeader(m *Menu, items []MenuItem, header func(), panel ...Style) int {
	if !m.Open || len(items) == 0 {
		return -1
	}
	if m.mode == 0 {
		m.mode = 1
		if u.PointerTouch() && u.Width() < sheetBelow {
			m.mode = 2
		}
	}
	sheet := m.mode == 2
	var s Style
	if len(panel) > 0 {
		s = panel[0]
	}
	if sheet {
		s.W = Fill()
		if s.Class == "" {
			sheetDefaults(&s)
			if s.Pad == (Edges{}) {
				s.Pad = All(8)
			}
		}
	} else if s.Class == "" {
		menuDefaults(&s)
	}
	s.Role = RoleMenu
	s.Hit = true
	rowHeight, detailHeight := float32(menuRowHeight), float32(14)
	limit := u.Height() - 2*menuMargin
	rowPad, rowRadius, labelSize, detailSize := XY(8, 0), float32(6), float32(0), float32(12)
	if sheet {
		rowHeight, detailHeight, limit = sheetRowHeight, 18, u.Height()-sheetTop
		rowPad, rowRadius, labelSize, detailSize = XY(12, 0), 10, 16, 13
	}

	if m.openSub > len(items) || (m.openSub > 0 && len(items[m.openSub-1].Items) == 0) {
		m.openSub, m.subActive, m.subHovered = 0, 0, 0
	}
	// Where Popup puts the panel, to tell whether a submenu fits beside it.
	panelW := float32(menuWidth)
	if s.W.mode == sizePx {
		panelW = s.W.value
	}
	panelX := m.X
	if panelX+panelW > u.Width() {
		panelX -= panelX + panelW - u.Width() + 8
	}
	panelX = max(panelX, 0)
	fitsRight := panelX+2*panelW+menuBesideGap+menuMargin <= u.Width()
	beside := !sheet && (fitsRight || panelX-menuBesideGap-panelW >= menuMargin)
	flip := beside && !fitsRight
	drilled := m.openSub > 0 && !beside
	shown := items
	if drilled {
		shown = items[m.openSub-1].Items
	}
	var subItems []MenuItem
	if beside && m.openSub > 0 {
		subItems = items[m.openSub-1].Items
	}
	inSub := len(subItems) > 0 && m.subActive > 0
	itemH := func(item MenuItem) float32 {
		h := rowHeight
		if item.Detail != "" {
			h += detailHeight
		}
		if item.Separator {
			h += menuRuleHeight
		}
		return h
	}
	listH := func(list []MenuItem) float32 {
		var h float32
		for i, item := range list {
			if i > 0 {
				h += s.Gap
			}
			h += itemH(item)
		}
		return h
	}
	step := func(at *int, n int) {
		switch {
		case u.KeyPressed(KeyDown):
			*at = *at%n + 1
		case u.KeyPressed(KeyUp):
			*at--
			if *at < 1 {
				*at = n
			}
		case u.KeyPressed(KeyHome):
			*at = 1
		case u.KeyPressed(KeyEnd):
			*at = n
		}
	}

	count := len(shown)
	before := m.active
	if inSub {
		step(&m.subActive, len(subItems))
		if u.KeyPressed(KeyLeft) {
			m.subActive = 0
		}
	} else {
		step(&m.active, count)
		opens := !drilled && m.active > 0 && len(shown[m.active-1].Items) > 0
		if m.active != before && beside {
			m.openSub, m.subActive = 0, 0
			if opens {
				m.openSub = m.active
			}
		}
		switch {
		case opens && u.KeyPressed(KeyRight):
			m.openSub, m.subActive = m.active, 1
			if !beside {
				m.active = 1
			}
			u.Wake()
		case drilled && u.KeyPressed(KeyLeft):
			m.active = m.openSub
			m.openSub, m.subActive, m.confirm = 0, 0, 0
			u.Wake()
		}
	}

	var headerH, backH float32
	if m.headerH > 0 && !drilled {
		headerH = m.headerH + s.Gap
	}
	if drilled {
		backH = rowHeight + s.Gap
	}
	height := headerH + backH + listH(shown) + s.Pad.Top + s.Pad.Bottom
	if height > limit {
		height, s.MaxH, s.Scroll = limit, limit, true
		if m.active != before && m.active > 0 {
			top := headerH + backH
			for _, item := range shown[:m.active-1] {
				top += itemH(item) + s.Gap
			}
			target := max(0, top-(height-itemH(shown[m.active-1]))/2)
			s.ScrollTo = &target
		}
	}
	panelY := max(menuMargin, min(m.Y, u.Height()-height-menuMargin))

	drawItem := func(item MenuItem, lit, focus, confirming, opens bool) Response {
		if item.Separator {
			u.Column(Style{W: Fill(), H: Px(menuRuleHeight), Justify: Center}, func() {
				u.Column(Style{W: Fill(), H: Px(1), Bg: Line}, func() {})
			})
		}
		row := Style{W: Fill(), H: Px(rowHeight), Pad: rowPad, Gap: 8, Align: Center, Radius: rowRadius, Hit: true, Role: RoleMenuItem}
		if item.Detail != "" {
			row.H = Px(rowHeight + detailHeight)
		}
		if lit {
			row.Bg = Hover
		}
		return u.Row(row, func() {
			if focus {
				u.u8Op(opFocus, 2)
			}
			label, color := item.Label, Ink
			if confirming {
				label = item.Confirm
			}
			if item.Danger {
				color = Danger
			}
			labelStyle := TextStyle{Size: labelSize, Color: color, Ellipsis: true, W: Fill()}
			if item.Detail == "" {
				u.Text(label, labelStyle)
			} else {
				u.Column(Style{W: Fill()}, func() {
					u.Text(label, labelStyle)
					u.Text(item.Detail, TextStyle{Size: detailSize, Color: Muted, Ellipsis: true, W: Fill()})
				})
			}
			switch {
			case item.Mark == MarkRadio:
				ring := Style{W: Px(16), H: Px(16), Align: Center, Justify: Center, Border: Muted, BorderW: 2, Radius: 8}
				if item.Checked {
					ring.Border = Accent
				}
				u.Column(ring, func() {
					if item.Checked {
						u.Column(Style{W: Px(8), H: Px(8), Bg: Accent, Radius: 4}, func() {})
					}
				})
			case item.Mark == MarkCheck:
				box := Style{W: Px(16), H: Px(16), Align: Center, Justify: Center, Border: Muted, BorderW: 2, Radius: 4}
				if item.Checked {
					box.Bg, box.Border = Accent, Accent
				}
				u.Column(box, func() {
					if item.Checked {
						u.Icon(menuCheckSvg, Style{W: Px(12), Fg: Background})
					}
				})
			case opens:
				chevron := menuMoreSvg
				if flip {
					chevron = menuBackSvg
				}
				u.Icon(chevron, Style{W: Px(16), Fg: Muted})
			}
		})
	}

	chosen, chosenSub, hovered, subHovered := -1, -1, 0, 0
	subY := panelY
	rows := func() {
		if m.active == 0 && !inSub {
			u.u8Op(opFocus, 2)
		}
		if header != nil && !drilled {
			if drawn := u.Column(Style{W: Fill(), Hit: true}, header); drawn.Found && drawn.H != m.headerH {
				m.headerH = drawn.H
				u.Wake()
			}
		}
		if drilled {
			parent := items[m.openSub-1]
			back := u.Row(Style{W: Fill(), H: Px(rowHeight), Pad: rowPad, Gap: 8, Align: Center, Radius: rowRadius, Hit: true, Role: RoleMenuItem, Label: "Back"}, func() {
				u.Icon(menuBackSvg, Style{W: Px(16), Fg: Muted})
				u.Text(parent.Label, TextStyle{Size: labelSize, Bold: true, Color: Ink, Ellipsis: true, W: Fill()})
			})
			if back.Clicked {
				m.active = m.openSub
				m.openSub, m.subActive, m.confirm = 0, 0, 0
				u.Wake()
			}
		}
		for i, item := range shown {
			position := i + 1
			opens := !drilled && len(item.Items) > 0
			openHere := opens && beside && m.openSub == position
			r := drawItem(item, position == m.active || openHere, position == m.active && !inSub, position == m.confirm, opens)
			if openHere {
				subY = r.Y
			}
			if r.Hovered {
				hovered = position
			}
			if !r.Clicked {
				continue
			}
			switch {
			case opens:
				m.openSub, m.subActive, m.confirm = position, 1, 0
				if beside && r.Hovered {
					m.subActive = 0
				}
				if !beside {
					m.active = 0
				}
				u.Wake()
			case item.Confirm != "" && m.confirm != position:
				m.confirm = position
				u.Wake()
			case drilled:
				chosen, chosenSub = m.openSub-1, i
			default:
				chosen = i
			}
		}
	}
	flyout := func() {
		h, room := listH(subItems)+s.Pad.Top+s.Pad.Bottom, u.Height()-2*menuMargin
		f := s
		f.W, f.Absolute, f.MaxH, f.Scroll, f.ScrollTo, f.Key = Px(panelW), true, room, h > room, nil, "qui/menu/sub"
		f.X = panelW + menuBesideGap
		if flip {
			f.X = -(panelW + menuBesideGap)
		}
		f.Y = min(max(subY-s.Pad.Top, menuMargin), max(menuMargin, u.Height()-menuMargin-min(h, room))) - panelY
		u.Column(f, func() {
			for j, item := range subItems {
				position := j + 1
				r := drawItem(item, position == m.subActive, inSub && position == m.subActive, false, false)
				if r.Hovered {
					subHovered = position
				}
				if r.Clicked {
					chosen, chosenSub = m.openSub-1, j
				}
			}
		})
	}
	var dismissed bool
	if sheet {
		dismissed = u.Sheet("qui/menu", s, rows)
	} else {
		dismissed = u.Popup("qui/menu", m.X, panelY, Style{W: Px(panelW)}, func() {
			u.Column(s, rows)
			if len(subItems) > 0 {
				flyout()
			}
		})
	}
	if hovered != m.hovered {
		if hovered != 0 {
			m.active = hovered
			if beside && !drilled {
				if len(shown[hovered-1].Items) > 0 {
					if m.openSub != hovered {
						m.openSub, m.subActive = hovered, 0
					}
				} else {
					m.openSub, m.subActive = 0, 0
				}
			}
		} else if m.active == m.hovered {
			m.active = 0
		}
		m.hovered = hovered
		u.Wake()
	}
	if subHovered != m.subHovered {
		if subHovered != 0 {
			m.subActive = subHovered
		} else if m.subActive == m.subHovered {
			m.subActive = 0
		}
		m.subHovered = subHovered
		u.Wake()
	}
	if chosen >= 0 {
		m.Sub = chosenSub
	}
	if chosen >= 0 || dismissed {
		m.Open = false
		u.Wake()
	}
	return chosen
}

func menuDefaults(s *Style) {
	if s.W == (Size{}) {
		s.W = Px(menuWidth)
	}
	if s.Bg == 0 {
		s.Bg = Raised
	}
	if s.Border == 0 {
		s.Border = Line
	}
	if s.BorderW == 0 {
		s.BorderW = 1
	}
	if s.Radius == 0 {
		s.Radius = 8
	}
	if s.Pad == (Edges{}) {
		s.Pad = All(6)
	}
	if s.Shadow == (BoxShadow{}) {
		s.Shadow = BoxShadow{Color: Shadow, Blur: 16, Y: 4}
	}
}
