package io.github.aaron_gh.guestdroid;

import android.view.KeyEvent;

/** Linux input codes for host keys that arrive without a scan code (virtual keys). */
final class Keys {
    private Keys() {
    }

    static int linuxCode(int keyCode) {
        switch (keyCode) {
            case KeyEvent.KEYCODE_BACK: return 158;          // KEY_BACK
            case KeyEvent.KEYCODE_HOME: return 172;          // KEY_HOMEPAGE
            case KeyEvent.KEYCODE_MENU: return 139;          // KEY_MENU
            case KeyEvent.KEYCODE_APP_SWITCH: return 580;    // KEY_APPSELECT
            case KeyEvent.KEYCODE_DPAD_UP: return 103;
            case KeyEvent.KEYCODE_DPAD_DOWN: return 108;
            case KeyEvent.KEYCODE_DPAD_LEFT: return 105;
            case KeyEvent.KEYCODE_DPAD_RIGHT: return 106;
            case KeyEvent.KEYCODE_DPAD_CENTER: return 353;   // KEY_SELECT
            case KeyEvent.KEYCODE_ENTER: return 28;
            case KeyEvent.KEYCODE_DEL: return 14;            // KEY_BACKSPACE
            case KeyEvent.KEYCODE_FORWARD_DEL: return 111;   // KEY_DELETE
            case KeyEvent.KEYCODE_TAB: return 15;
            case KeyEvent.KEYCODE_SPACE: return 57;
            case KeyEvent.KEYCODE_ESCAPE: return 1;
            default: return 0;
        }
    }
}
