// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.ikadmium.hdfury;

import android.content.ContentResolver;
import android.content.Intent;
import android.content.UriPermission;
import android.content.pm.ActivityInfo;
import android.database.Cursor;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.provider.DocumentsContract;
import android.util.Log;
import android.view.Display;

import org.libsdl.app.SDLActivity;

import java.util.ArrayList;

/**
 * The game's activity: SDL's own, with SDL linked into the game's library.
 * SDLActivity loads the libraries named here and calls SDL_main (the game's
 * main(), game/main.cpp) from the last one on a thread of its own.
 *
 * Also the game's way to a folder in shared storage (the Storage Access
 * Framework), which SDL has no folder picker for: pickFolder() asks for one
 * and keeps the permission across restarts; the tree* methods list a folder
 * and open its files for the save mirror (game/android_saves.cpp). Paths in
 * a folder are '/'-separated, relative to it. All of them are static, called
 * from native code (ui/src/folder_pick.cpp) on any thread.
 */
public class HdfuryActivity extends SDLActivity {
    private static final String TAG = "hdfury";
    private static final int PICK_FOLDER = 0x4844;   /* "HD" */

    @Override
    protected String[] getLibraries() {
        return new String[] { "main" };
    }

    /* Landscape, either way up, whatever the window: SDL asks for an
     * orientation of its own as it makes one (any, for a resizable window
     * like ours), which would replace the manifest's. */
    @Override
    public void setOrientationBis(int w, int h, boolean resizable, String hint) {
        setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE);
    }

    /* The display's refresh rate now, then every one it has at this
     * resolution, in Hz (game/frame_pacing.cpp). */
    public static float[] displayRates() {
        final Display d = ((SDLActivity) getContext()).getDisplay();
        final Display.Mode now = d.getMode();
        final ArrayList<Float> all = new ArrayList<>();
        all.add(now.getRefreshRate());
        for (Display.Mode m : d.getSupportedModes())
            if (m.getPhysicalWidth() == now.getPhysicalWidth() && m.getPhysicalHeight() == now.getPhysicalHeight())
                all.add(m.getRefreshRate());
        final float[] out = new float[all.size()];
        for (int i = 0; i < out.length; i++) out[i] = all.get(i);
        return out;
    }

    /* The folder the player picked (a content:// tree address), or null. */
    private static native void onFolderPicked(String treeUri);

    public static void pickFolder() {
        final SDLActivity a = (SDLActivity) getContext();
        a.runOnUiThread(() -> {
            Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
            i.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_WRITE_URI_PERMISSION
                     | Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION);
            try {
                a.startActivityForResult(i, PICK_FOLDER);
            } catch (Exception e) {
                Log.e(TAG, "no folder picker", e);
                onFolderPicked(null);
            }
        });
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        if (requestCode != PICK_FOLDER) {
            super.onActivityResult(requestCode, resultCode, data);
            return;
        }
        Uri tree = (resultCode == RESULT_OK && data != null) ? data.getData() : null;
        if (tree != null) {
            try {
                getContentResolver().takePersistableUriPermission(tree,
                        Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_WRITE_URI_PERMISSION);
            } catch (SecurityException e) {
                Log.e(TAG, "cannot keep the permission for " + tree, e);
                tree = null;
            }
        }
        onFolderPicked(tree == null ? null : tree.toString());
    }

    /* Still allowed to read and write the folder (the player can take the
     * permission back in the system's settings). */
    public static boolean treeUsable(String treeUri) {
        Uri tree = Uri.parse(treeUri);
        for (UriPermission p : getContext().getContentResolver().getPersistedUriPermissions())
            if (p.getUri().equals(tree) && p.isReadPermission() && p.isWritePermission()) return true;
        return false;
    }

    /* The folder's name to show: its path in the storage it is on
     * (primary:Documents/WipEout HD -> Documents/WipEout HD). */
    public static String treeName(String treeUri) {
        String id = DocumentsContract.getTreeDocumentId(Uri.parse(treeUri));
        int colon = id.indexOf(':');
        return colon >= 0 ? id.substring(colon + 1) : id;
    }

    /* Every file under the folder: "relative/path\tsize\tlastModified" (ms). */
    public static String[] treeList(String treeUri) {
        ArrayList<String> out = new ArrayList<>();
        try {
            Uri tree = Uri.parse(treeUri);
            list(getContext().getContentResolver(), tree, DocumentsContract.getTreeDocumentId(tree), "", out);
        } catch (Exception e) {
            Log.e(TAG, "cannot list " + treeUri, e);
            return null;
        }
        return out.toArray(new String[0]);
    }

    private static void list(ContentResolver cr, Uri tree, String docId, String prefix, ArrayList<String> out) {
        Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, docId);
        String[] cols = { DocumentsContract.Document.COLUMN_DOCUMENT_ID, DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                          DocumentsContract.Document.COLUMN_MIME_TYPE, DocumentsContract.Document.COLUMN_SIZE,
                          DocumentsContract.Document.COLUMN_LAST_MODIFIED };
        try (Cursor c = cr.query(children, cols, null, null, null)) {
            if (c == null) return;
            while (c.moveToNext()) {
                String id = c.getString(0), name = c.getString(1), mime = c.getString(2);
                if (DocumentsContract.Document.MIME_TYPE_DIR.equals(mime)) {
                    list(cr, tree, id, prefix + name + "/", out);
                } else {
                    out.add(prefix + name + "\t" + c.getLong(3) + "\t" + c.getLong(4));
                }
            }
        }
    }

    /* The document id of a child by name, or null. */
    private static String child(ContentResolver cr, Uri tree, String parentId, String name) {
        Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, parentId);
        String[] cols = { DocumentsContract.Document.COLUMN_DOCUMENT_ID, DocumentsContract.Document.COLUMN_DISPLAY_NAME };
        try (Cursor c = cr.query(children, cols, null, null, null)) {
            if (c == null) return null;
            while (c.moveToNext())
                if (name.equals(c.getString(1))) return c.getString(0);
        }
        return null;
    }

    /* A file in the folder opened: mode "r" (it must exist) or "w" (made, with
     * its directories, if missing; emptied first). A descriptor the caller
     * owns, or -1. */
    public static int treeOpen(String treeUri, String path, String mode) {
        try {
            ContentResolver cr = getContext().getContentResolver();
            Uri tree = Uri.parse(treeUri);
            String id = DocumentsContract.getTreeDocumentId(tree);
            String[] parts = path.split("/");
            boolean write = mode.startsWith("w");
            for (int i = 0; i < parts.length; i++) {
                boolean last = i == parts.length - 1;
                String next = child(cr, tree, id, parts[i]);
                if (next == null) {
                    if (!write) return -1;
                    Uri made = DocumentsContract.createDocument(cr, DocumentsContract.buildDocumentUriUsingTree(tree, id),
                            last ? "application/octet-stream" : DocumentsContract.Document.MIME_TYPE_DIR, parts[i]);
                    if (made == null) return -1;
                    next = DocumentsContract.getDocumentId(made);
                }
                id = next;
            }
            ParcelFileDescriptor pfd = cr.openFileDescriptor(DocumentsContract.buildDocumentUriUsingTree(tree, id),
                                                             write ? "rwt" : "r");
            return pfd == null ? -1 : pfd.detachFd();
        } catch (Exception e) {
            Log.e(TAG, "cannot open " + path + " in " + treeUri, e);
            return -1;
        }
    }
}
