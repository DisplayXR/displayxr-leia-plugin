// Copyright 2026, Leia Inc / DisplayXR
// SPDX-License-Identifier: Apache-2.0

package com.leia.displayxr.scam;

import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.ServiceConnection;
import android.os.Build;
import android.os.IBinder;
import android.os.Parcel;

import java.util.concurrent.CountDownLatch;
import java.util.concurrent.Executor;
import java.util.concurrent.TimeUnit;

/**
 * The stereo camera source's link to the display-config service, built into a
 * dex that the plug-in .so carries and loads with InMemoryDexClassLoader (the
 * plug-in ships no Java of its own otherwise).
 *
 * read(): bind com.leialoft.display.config's ConfigServiceReadWrite exactly as
 * the CNSDK core does (action android.os.IConfigReadWriteInterface), call
 * readDisplayConfig (FIRST_CALL_TRANSACTION, descriptor
 * android.os.IConfigReadWriteInterface) and unbind; bounded by a timeout.
 */
public final class DisplayConfigBridge {
    private static final String PKG = "com.leialoft.display.config";
    private static final String CLS = "com.leialoft.display.config.service.ConfigServiceReadWrite";
    private static final String IFACE = "android.os.IConfigReadWriteInterface";

    /** Why the last read() returned null. */
    public static volatile String lastError = "";

    private DisplayConfigBridge() {}

    private static Context app(Context ctx) {
        Context a = ctx.getApplicationContext();
        return a != null ? a : ctx;
    }

    /** The served display config JSON, or null (lastError says why). Never call it on the main thread. */
    public static String read(Context ctx, long timeoutMs) {
        lastError = "";
        final Context c = app(ctx);
        final CountDownLatch latch = new CountDownLatch(1);
        final IBinder[] binder = new IBinder[1];
        final String[] why = new String[] {"no connection within " + timeoutMs + " ms"};
        ServiceConnection conn = new ServiceConnection() {
            @Override
            public void onServiceConnected(ComponentName name, IBinder service) {
                binder[0] = service;
                latch.countDown();
            }

            @Override
            public void onServiceDisconnected(ComponentName name) {}

            @Override
            public void onNullBinding(ComponentName name) {
                why[0] = "the service returned a null binding";
                latch.countDown();
            }

            @Override
            public void onBindingDied(ComponentName name) {
                why[0] = "the binding died";
                latch.countDown();
            }
        };
        Intent intent = new Intent(IFACE);
        intent.setClassName(PKG, CLS);
        boolean bound;
        try {
            if (Build.VERSION.SDK_INT >= 29) {
                // Callbacks on the binder thread: no dependency on a free main looper.
                Executor direct = new Executor() {
                    @Override
                    public void execute(Runnable r) {
                        r.run();
                    }
                };
                bound = c.bindService(intent, Context.BIND_AUTO_CREATE, direct, conn);
            } else {
                bound = c.bindService(intent, conn, Context.BIND_AUTO_CREATE);
            }
        } catch (Throwable t) {
            lastError = "bindService threw " + t;
            return null;
        }
        try {
            if (!bound) {
                lastError = "bindService refused (" + PKG + " not installed or not visible to this process)";
                return null;
            }
            if (!latch.await(timeoutMs, TimeUnit.MILLISECONDS) || binder[0] == null) {
                lastError = why[0];
                return null;
            }
            Parcel data = Parcel.obtain();
            Parcel reply = Parcel.obtain();
            try {
                data.writeInterfaceToken(IFACE);
                if (!binder[0].transact(IBinder.FIRST_CALL_TRANSACTION, data, reply, 0)) {
                    lastError = "readDisplayConfig transaction not handled";
                    return null;
                }
                reply.readException();
                String json = reply.readString();
                if (json == null) {
                    lastError = "readDisplayConfig returned null";
                }
                return json;
            } finally {
                data.recycle();
                reply.recycle();
            }
        } catch (Throwable t) {
            lastError = "readDisplayConfig failed: " + t;
            return null;
        } finally {
            try {
                c.unbindService(conn);
            } catch (Throwable ignored) {
            }
        }
    }
}
