#include <assert.h>
#include <stdbool.h>
#include <string.h>
#include <emscripten/html5.h>
#include <GLFW/glfw3.h>

// Supply browser snapshots without requiring a physical controller in CI.
static EmscriptenGamepadEvent pads[2];
static int status_result = EMSCRIPTEN_RESULT_SUCCESS;
static int sample_result = EMSCRIPTEN_RESULT_SUCCESS;

EMSCRIPTEN_RESULT emscripten_sample_gamepad_data(void) { return sample_result; }
int emscripten_get_num_gamepads(void) { return 2; }
EMSCRIPTEN_RESULT emscripten_get_gamepad_status(int index, EmscriptenGamepadEvent *out) {
  assert(index >= 0 && index < 2);
  *out = pads[index];
  return status_result;
}

int main(void) {
  GLFWgamepadstate state;
  pads[0].connected = true;
  strcpy(pads[0].mapping, "standard");
  strcpy(pads[0].id, "DualSense Wireless Controller");
  pads[0].numButtons = 8;
  pads[0].digitalButton[0] = true;
  pads[0].analogButton[6] = 0.75;
  pads[1] = pads[0];
  strcpy(pads[1].id, "Xbox Wireless Controller");

  const char *first = glfwGetGamepadName(0);
  assert(first && strcmp(first, pads[0].id) == 0);
  assert(strcmp(glfwGetGamepadName(1), pads[1].id) == 0);
  assert(glfwGetGamepadState(0, &state));
  assert(state.buttons[GLFW_GAMEPAD_BUTTON_A] == GLFW_PRESS);
  assert(state.axes[GLFW_GAMEPAD_AXIS_LEFT_TRIGGER] == 0.5f);
  assert(strcmp(first, pads[0].id) == 0);

  assert(!glfwGetGamepadName(-1));
  assert(!glfwGetGamepadName(2));
  assert(!glfwGetGamepadState(-1, &state));
  assert(!glfwGetGamepadState(2, &state));
  pads[0].connected = false;
  assert(!glfwGetGamepadName(0));
  assert(!glfwGetGamepadState(0, &state));
  pads[0].connected = true;
  strcpy(pads[0].id, "Replacement pad");
  assert(strcmp(glfwGetGamepadName(0), "Replacement pad") == 0);
  pads[0].mapping[0] = 0;
  assert(!glfwGetGamepadName(0));
  assert(!glfwGetGamepadState(0, &state));
  pads[1].id[0] = 0;
  assert(!glfwGetGamepadName(1));
  assert(glfwGetGamepadState(1, &state));
  strcpy(pads[1].id, "Xbox Wireless Controller");
  status_result = EMSCRIPTEN_RESULT_FAILED;
  assert(!glfwGetGamepadName(1));
  assert(!glfwGetGamepadState(1, &state));
  status_result = EMSCRIPTEN_RESULT_SUCCESS;
  sample_result = EMSCRIPTEN_RESULT_FAILED;
  assert(!glfwGetGamepadName(1));
  assert(!glfwGetGamepadState(1, &state));
  return 0;
}
