package com.thru3d.hvr;

import android.app.Activity;
import android.view.Surface;
import android.view.SurfaceView;
import android.view.View;
import android.view.ViewGroup;

/** Finds the surface of Godot's view for shim.cpp. */
public final class HvrWindow {
    public static Surface find(Activity activity) {
        return find(activity.getWindow().getDecorView());
    }

    private static Surface find(View view) {
        if (view instanceof SurfaceView) {
            Surface surface = ((SurfaceView) view).getHolder().getSurface();
            if (surface != null && surface.isValid()) return surface;
        }
        if (view instanceof ViewGroup) {
            ViewGroup group = (ViewGroup) view;
            for (int i = 0; i < group.getChildCount(); i++) {
                Surface surface = find(group.getChildAt(i));
                if (surface != null) return surface;
            }
        }
        return null;
    }
}
