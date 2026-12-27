/*
 * Copyright 2011-2022 Arx Libertatis Team (see the AUTHORS file)
 *
 * This file is part of Arx Libertatis.
 *
 * Arx Libertatis is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * Arx Libertatis is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with Arx Libertatis.  If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef ARX_INPUT_SDL2INPUTBACKEND_H
#define ARX_INPUT_SDL2INPUTBACKEND_H

#include <stddef.h>
#include <string>
#include <vector>

#include <SDL.h>

#include "input/InputBackend.h"
#include "input/InputKey.h"
#include "input/Keyboard.h"
#include "input/Mouse.h"
#include "input/TextInput.h"
#include "math/Vector.h"
#include "math/Types.h"
#include "platform/Platform.h"
#include "window/SDL2Window.h"

class SDL2InputBackend final : public InputBackend {
	
public:
	
	explicit SDL2InputBackend(SDL2Window * window);
	
	bool update() override;
	
	// Mouse
	bool setMouseMode(Mouse::Mode mode) override;
	bool getAbsoluteMouseCoords(int & absX, int & absY) const override;
	void setAbsoluteMouseCoords(int absX, int absY) override;
	void getRelativeMouseCoords(int & relX, int & relY, int & wheelDir) const override;
	void getMouseButtonClickCount(int buttonId, int & numClick, int & numUnClick) const override;
#ifdef ANDROID
	bool isTouchTap() const override;
#endif
	void moveCursor(const Vec2f & pixels) override;
	
	// Gamepad
	Vec2f getMoveStick() const override { return m_moveStick; }
	Vec2f getLookStick() const override { return m_lookStick; }
	
	// Keyboard
	bool isKeyboardKeyPressed(int keyId) const override;
	void startTextInput(const Rect & box, TextInputHandler * handler) override;
	void stopTextInput() override;
	std::string getKeyName(Keyboard::Key key) const override;
	
	void onEvent(const SDL_Event & event);
    void destroyGamePads();
    void rescanGameControllers();
    
private:
    // Every connected gamepad is used, the launcher's on-screen sticks (a virtual one) too
    struct GamePad {
        SDL_GameController * controller;
        SDL_JoystickID id;
        // The key or the mouse button each held button stands for, Keyboard::Key_Invalid if there is none
        InputKeyId held[SDL_CONTROLLER_BUTTON_MAX];
        // Where the axes were when the app went to the background: SDL is not told of a stick let go there, an axis
        // does not count until it moves
        bool axisStale[SDL_CONTROLLER_AXIS_MAX];
        Sint16 staleValue[SDL_CONTROLLER_AXIS_MAX];
    };
    std::vector<GamePad> m_pads;
    SDL2Window * m_window;
	
	TextInputHandler * m_textHandler;
	std::string m_editText;
	size_t m_editCursorPos;
	size_t m_editCursorLength;
	
	int wheel;
	Vec2i cursorAbs;
	Vec2i cursorRel;
	Vec2i cursorRelAccum;
	bool cursorInWindow;
	bool keyStates[Keyboard::KeyCount];
	size_t clickCount[Mouse::ButtonCount];
	size_t unclickCount[Mouse::ButtonCount];
	
	int currentWheel;
	size_t currentClickCount[Mouse::ButtonCount];
	size_t currentUnclickCount[Mouse::ButtonCount];

#ifdef ANDROID
	// A tap moved the visible cursor in the events since the last update()
	bool touchMovedCursor;
	// Touch presses and releases held back until the next update(), see onEvent()
	size_t deferredClickCount[Mouse::ButtonCount];
	size_t deferredUnclickCount[Mouse::ButtonCount];
	// A finger went down on the screen in the events since the last update() / before that
	bool fingerDownInBatch;
	bool fingerDownInLastBatch;
	// What isTouchTap() reports for this frame
	bool touchTap;
#endif

    // How many buttons of the gamepads hold each key, apart from the keyboard's own state
    unsigned padKeyCount[Keyboard::KeyCount];
    bool triggerHeld[2];
    Vec2f m_moveStick;
    Vec2f m_lookStick;
    Vec2f cursorRemainder;

    void updateGamePads();
    float getPadAxis(GamePad & pad, SDL_GameControllerAxis axis);
    void pressPadButton(GamePad & pad, int button);
    void releasePadButton(GamePad & pad, int button);
    void releasePadButtons(GamePad & pad);
    void pressMouseButton(Mouse::Button button, size_t * clicks);
};

#endif // ARX_INPUT_SDL2INPUTBACKEND_H
