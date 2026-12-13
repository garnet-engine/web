#include <stdbool.h>
#include <string.h>
#include <emscripten/html5.h>
#include <GLFW/glfw3.h>

// The browser can expose disconnected slots and devices with custom layouts.
static bool standard_gamepad(int jid, EmscriptenGamepadEvent *pad) {
  if (jid < 0 || jid > GLFW_JOYSTICK_LAST) return false;
  if (emscripten_sample_gamepad_data() != EMSCRIPTEN_RESULT_SUCCESS) return false;
  if (jid >= emscripten_get_num_gamepads()) return false;
  if (emscripten_get_gamepad_status(jid, pad) != EMSCRIPTEN_RESULT_SUCCESS) return false;
  return pad->connected && strcmp(pad->mapping, "standard") == 0;
}

const char *glfwGetGamepadName(int jid) {
  EmscriptenGamepadEvent pad;
  if (!standard_gamepad(jid, &pad) || !pad.id[0]) return NULL;

  // The name must remain valid when the caller queries another controller.
  static char names[GLFW_JOYSTICK_LAST + 1][sizeof(pad.id)];
  memcpy(names[jid], pad.id, sizeof(pad.id));
  names[jid][sizeof(pad.id) - 1] = '\0';
  return names[jid];
}

// Maps a browser "standard" gamepad onto GLFW's gamepad layout.
int glfwGetGamepadState(int jid, GLFWgamepadstate *state) {
  EmscriptenGamepadEvent pad;
  if (!standard_gamepad(jid, &pad)) return GLFW_FALSE;

  // Standard mapping button index for each GLFW gamepad button.
  static const int buttons[GLFW_GAMEPAD_BUTTON_LAST + 1] = {
      0,  // A
      1,  // B
      2,  // X
      3,  // Y
      4,  // left bumper
      5,  // right bumper
      8,  // back
      9,  // start
      16, // guide
      10, // left thumb
      11, // right thumb
      12, // dpad up
      15, // dpad right
      13, // dpad down
      14, // dpad left
  };
  for (int i = 0; i <= GLFW_GAMEPAD_BUTTON_LAST; i++) {
    int b = buttons[i];
    state->buttons[i] = b < pad.numButtons && pad.digitalButton[b] ? GLFW_PRESS : GLFW_RELEASE;
  }
  for (int i = 0; i < 4; i++) state->axes[i] = i < pad.numAxes ? (float)pad.axis[i] : 0.0f;
  // Triggers are analog buttons 6 and 7 (0..1); GLFW reports -1..1.
  state->axes[GLFW_GAMEPAD_AXIS_LEFT_TRIGGER] = pad.numButtons > 6 ? (float)pad.analogButton[6] * 2.0f - 1.0f : -1.0f;
  state->axes[GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER] = pad.numButtons > 7 ? (float)pad.analogButton[7] * 2.0f - 1.0f : -1.0f;
  return GLFW_TRUE;
}
