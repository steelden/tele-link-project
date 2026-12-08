/*
This file is part of TeleLink,
a desktop application based on Telegram Desktop.
*/
#pragma once

#include "settings/settings_type.h"

namespace Ui {
class VerticalLayout;
} // namespace Ui

namespace Window {
class SessionController;
} // namespace Window

namespace Settings {

// The settings of the meetings: the "Open meeting" button, the meetings of
// Outlook (the periods, the refresh, the reminders).
[[nodiscard]] Type MeetingsId();

// The choice of a color: of the theme (nullopt), a preset or a custom one.
void AddNotificationColorButton(
	not_null<Ui::VerticalLayout*> container,
	not_null<Window::SessionController*> controller,
	rpl::producer<QString> title,
	std::optional<QColor> initial,
	Fn<void(std::optional<QColor>)> save);

} // namespace Settings
