package com.yataidon.app;

import android.database.Cursor;
import android.database.MatrixCursor;
import android.net.Uri;
import android.os.CancellationSignal;
import android.os.ParcelFileDescriptor;
import android.provider.DocumentsContract;
import android.provider.DocumentsContract.Document;
import android.provider.DocumentsContract.Root;
import android.provider.DocumentsProvider;
import android.webkit.MimeTypeMap;

import java.io.File;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.util.Locale;

// Shows the app folder in the system Files app, which is the only way for users to
// reach it: other apps cannot open Android/data. Document IDs are paths below the
// app folder, starting with "/".
public class GameDataProvider extends DocumentsProvider {
    private static final String ROOT = "/";
    private static final String[] ROOT_COLUMNS = {
            Root.COLUMN_ROOT_ID, Root.COLUMN_DOCUMENT_ID, Root.COLUMN_TITLE, Root.COLUMN_ICON, Root.COLUMN_FLAGS,
            Root.COLUMN_AVAILABLE_BYTES};
    private static final String[] DOCUMENT_COLUMNS = {
            Document.COLUMN_DOCUMENT_ID, Document.COLUMN_DISPLAY_NAME, Document.COLUMN_MIME_TYPE,
            Document.COLUMN_FLAGS, Document.COLUMN_SIZE, Document.COLUMN_LAST_MODIFIED};

    @Override
    public boolean onCreate() {
        return true;
    }

    private File base() throws IOException {
        return SplashActivity.appDir(getContext()).getCanonicalFile();
    }

    private File fileFor(String id) throws FileNotFoundException {
        try {
            File base = base();
            File file = new File(base, id).getCanonicalFile();
            if (file.toPath().startsWith(base.toPath())) return file;
        } catch (IOException e) {
            throw notFound(id, e);
        }
        throw new FileNotFoundException(id);
    }

    private String idFor(File file) throws FileNotFoundException {
        try {
            return ROOT + base().toPath().relativize(file.toPath());
        } catch (IOException e) {
            throw notFound(file.getPath(), e);
        }
    }

    private static FileNotFoundException notFound(String what, IOException cause) {
        FileNotFoundException e = new FileNotFoundException(what);
        e.initCause(cause);
        return e;
    }

    @Override
    public Cursor queryRoots(String[] projection) {
        MatrixCursor cursor = new MatrixCursor(projection != null ? projection : ROOT_COLUMNS);
        cursor.setNotificationUri(getContext().getContentResolver(), DocumentsContract.buildRootsUri(authority()));
        File dir = SplashActivity.appDir(getContext());
        String[] children = dir.list();
        // Empty when the game has only ever used the shared folder
        if (children == null || children.length == 0) return cursor;
        cursor.newRow()
                .add(Root.COLUMN_ROOT_ID, ROOT)
                .add(Root.COLUMN_DOCUMENT_ID, ROOT)
                .add(Root.COLUMN_TITLE, getContext().getString(R.string.app_name))
                .add(Root.COLUMN_ICON, R.mipmap.ic_launcher)
                .add(Root.COLUMN_FLAGS,
                        Root.FLAG_SUPPORTS_CREATE | Root.FLAG_LOCAL_ONLY | Root.FLAG_SUPPORTS_IS_CHILD)
                .add(Root.COLUMN_AVAILABLE_BYTES, dir.getUsableSpace());
        return cursor;
    }

    @Override
    public Cursor queryDocument(String id, String[] projection) throws FileNotFoundException {
        MatrixCursor cursor = new MatrixCursor(projection != null ? projection : DOCUMENT_COLUMNS);
        File file = fileFor(id);
        if (!file.exists()) throw new FileNotFoundException(id);
        addRow(cursor, file);
        return cursor;
    }

    @Override
    public Cursor queryChildDocuments(String parentId, String[] projection, String sortOrder)
            throws FileNotFoundException {
        MatrixCursor cursor = new MatrixCursor(projection != null ? projection : DOCUMENT_COLUMNS);
        cursor.setNotificationUri(getContext().getContentResolver(), childrenUri(parentId));
        File[] children = fileFor(parentId).listFiles();
        if (children == null) throw new FileNotFoundException(parentId);
        for (File child : children) addRow(cursor, child);
        return cursor;
    }

    private void addRow(MatrixCursor cursor, File file) throws FileNotFoundException {
        String id = idFor(file);
        boolean root = id.equals(ROOT);
        int flags = file.isDirectory() ? Document.FLAG_DIR_SUPPORTS_CREATE : Document.FLAG_SUPPORTS_WRITE;
        if (!root) flags |= Document.FLAG_SUPPORTS_DELETE | Document.FLAG_SUPPORTS_RENAME;
        cursor.newRow()
                .add(Document.COLUMN_DOCUMENT_ID, id)
                .add(Document.COLUMN_DISPLAY_NAME,
                        root ? getContext().getString(R.string.app_name) : file.getName())
                .add(Document.COLUMN_MIME_TYPE, mimeType(file))
                .add(Document.COLUMN_FLAGS, flags)
                .add(Document.COLUMN_SIZE, file.length())
                .add(Document.COLUMN_LAST_MODIFIED, file.lastModified());
    }

    private static String mimeType(File file) {
        if (file.isDirectory()) return Document.MIME_TYPE_DIR;
        String name = file.getName();
        String extension = name.substring(name.lastIndexOf('.') + 1).toLowerCase(Locale.ROOT);
        String type = MimeTypeMap.getSingleton().getMimeTypeFromExtension(extension);
        return type != null ? type : "application/octet-stream";
    }

    @Override
    public String getDocumentType(String id) throws FileNotFoundException {
        return mimeType(fileFor(id));
    }

    @Override
    public boolean isChildDocument(String parentId, String id) {
        try {
            return fileFor(id).toPath().startsWith(fileFor(parentId).toPath());
        } catch (FileNotFoundException e) {
            return false;
        }
    }

    @Override
    public ParcelFileDescriptor openDocument(String id, String mode, CancellationSignal signal)
            throws FileNotFoundException {
        return ParcelFileDescriptor.open(fileFor(id), ParcelFileDescriptor.parseMode(mode));
    }

    @Override
    public String createDocument(String parentId, String mimeType, String displayName) throws FileNotFoundException {
        boolean directory = Document.MIME_TYPE_DIR.equals(mimeType);
        String name = displayName.replace('/', '_');
        int dot = directory ? -1 : name.lastIndexOf('.');
        String stem = dot > 0 ? name.substring(0, dot) : name;
        String extension = dot > 0 ? name.substring(dot) : "";
        File file = child(parentId, name);
        for (int i = 1; file.exists(); i++) file = child(parentId, stem + " (" + i + ")" + extension);
        try {
            if (!(directory ? file.mkdir() : file.createNewFile())) throw new FileNotFoundException(file.getPath());
        } catch (IOException e) {
            throw notFound(file.getPath(), e);
        }
        notifyChildren(file);
        return idFor(file);
    }

    private File child(String parentId, String name) throws FileNotFoundException {
        return fileFor(parentId + "/" + name);
    }

    @Override
    public String renameDocument(String id, String displayName) throws FileNotFoundException {
        File from = fileFor(id);
        if (idFor(from).equals(ROOT)) throw new FileNotFoundException(id);
        File to = child(idFor(from.getParentFile()), displayName.replace('/', '_'));
        if (to.exists() || !from.renameTo(to)) throw new FileNotFoundException(id);
        revokeDocumentPermission(id);
        notifyChildren(to);
        return idFor(to);
    }

    @Override
    public void deleteDocument(String id) throws FileNotFoundException {
        File file = fileFor(id);
        if (idFor(file).equals(ROOT) || !deleteTree(file)) throw new FileNotFoundException(id);
        revokeDocumentPermission(id);
        notifyChildren(file);
    }

    private static boolean deleteTree(File file) {
        File[] children = file.listFiles();
        if (children != null) for (File child : children) deleteTree(child);
        return file.delete();
    }

    private String authority() {
        return getContext().getPackageName() + ".documents";
    }

    private Uri childrenUri(String parentId) {
        return DocumentsContract.buildChildDocumentsUri(authority(), parentId);
    }

    private void notifyChildren(File file) throws FileNotFoundException {
        getContext().getContentResolver().notifyChange(childrenUri(idFor(file.getParentFile())), null);
    }
}
