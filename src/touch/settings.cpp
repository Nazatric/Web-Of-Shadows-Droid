#include "touch/settings.h"

namespace wos::touch {

TouchSettings::TouchSettings() : rex::SettingOwner("touch") {}

TouchSettings& Settings() {
  static TouchSettings settings;
  return settings;
}

}  // namespace wos::touch
