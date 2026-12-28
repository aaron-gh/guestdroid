package io.github.aaron_gh.guestdroid;

import android.database.Cursor;
import android.database.MatrixCursor;
import android.os.CancellationSignal;
import android.os.ParcelFileDescriptor;
import android.provider.DocumentsContract.Document;
import android.provider.DocumentsContract.Root;
import android.provider.DocumentsProvider;
import android.webkit.MimeTypeMap;

import java.io.File;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.util.Properties;

/**
 * The shared storage of each installed Android version (its /data/media/0, the guest's
 * /storage/emulated/0) for the host's Files app and file pickers. Document IDs: "<version id>/<path>".
 */
public class StorageProvider extends DocumentsProvider {
    static final String AUTHORITY = "io.github.aaron_gh.guestdroid.storage";

    private static final String[] ROOT_COLUMNS = { Root.COLUMN_ROOT_ID, Root.COLUMN_FLAGS, Root.COLUMN_TITLE,
            Root.COLUMN_SUMMARY, Root.COLUMN_DOCUMENT_ID, Root.COLUMN_ICON, Root.COLUMN_AVAILABLE_BYTES };
    private static final String[] DOC_COLUMNS = { Document.COLUMN_DOCUMENT_ID, Document.COLUMN_DISPLAY_NAME,
            Document.COLUMN_MIME_TYPE, Document.COLUMN_SIZE, Document.COLUMN_LAST_MODIFIED, Document.COLUMN_FLAGS };

    @Override
    public boolean onCreate() {
        return true;
    }

    private File home() {
        return GuestService.guestHome(getContext());
    }

    /** The storage directory of a version, or null. */
    private File storage(String id) {
        if (id.contains("/") || id.startsWith(".") || !Installer.installed(home(), id)) return null;
        return new File(Installer.versionDir(home(), id), "rootfs/data/media/0");
    }

    private File file(String docId) throws FileNotFoundException {
        int slash = docId.indexOf('/');
        String id = slash < 0 ? docId : docId.substring(0, slash);
        String rel = slash < 0 ? "" : docId.substring(slash + 1);
        File base = storage(id);
        if (base == null) throw new FileNotFoundException(docId);
        File f = rel.isEmpty() ? base : new File(base, rel);
        try {
            String b = base.getCanonicalPath(), c = f.getCanonicalPath();
            if (!c.equals(b) && !c.startsWith(b + "/")) throw new FileNotFoundException(docId);
        } catch (IOException e) {
            throw new FileNotFoundException(docId);
        }
        return f;
    }

    private static String child(String parentId, String name) {
        return parentId + "/" + name;
    }

    @Override
    public Cursor queryRoots(String[] projection) {
        MatrixCursor c = new MatrixCursor(projection != null ? projection : ROOT_COLUMNS);
        String[] ids = Installer.versionsDir(home()).list();
        if (ids == null) return c;
        java.util.Arrays.sort(ids);
        for (String id : ids) {
            File s = storage(id);
            if (s == null) continue;
            s.mkdirs();
            Properties p = Installer.info(home(), id);
            MatrixCursor.RowBuilder r = c.newRow();
            r.add(Root.COLUMN_ROOT_ID, id);
            r.add(Root.COLUMN_FLAGS, Root.FLAG_SUPPORTS_CREATE | Root.FLAG_SUPPORTS_IS_CHILD);
            r.add(Root.COLUMN_TITLE, p.getProperty("description", id));
            r.add(Root.COLUMN_SUMMARY, getContext().getString(R.string.storage_root_summary));
            r.add(Root.COLUMN_DOCUMENT_ID, id);
            r.add(Root.COLUMN_ICON, android.R.drawable.sym_def_app_icon);
            r.add(Root.COLUMN_AVAILABLE_BYTES, s.getUsableSpace());
        }
        return c;
    }

    private void addRow(MatrixCursor c, String docId, File f) {
        MatrixCursor.RowBuilder r = c.newRow();
        int flags;
        String mime;
        if (f.isDirectory()) {
            mime = Document.MIME_TYPE_DIR;
            flags = Document.FLAG_DIR_SUPPORTS_CREATE | Document.FLAG_SUPPORTS_DELETE | Document.FLAG_SUPPORTS_RENAME;
        } else {
            mime = mimeType(f.getName());
            flags = Document.FLAG_SUPPORTS_WRITE | Document.FLAG_SUPPORTS_DELETE | Document.FLAG_SUPPORTS_RENAME;
        }
        if (!docId.contains("/")) flags &= ~(Document.FLAG_SUPPORTS_DELETE | Document.FLAG_SUPPORTS_RENAME);
        r.add(Document.COLUMN_DOCUMENT_ID, docId);
        r.add(Document.COLUMN_DISPLAY_NAME, docId.contains("/") ? f.getName()
                : Installer.info(home(), docId).getProperty("description", docId));
        r.add(Document.COLUMN_MIME_TYPE, mime);
        r.add(Document.COLUMN_SIZE, f.isDirectory() ? null : f.length());
        r.add(Document.COLUMN_LAST_MODIFIED, f.lastModified());
        r.add(Document.COLUMN_FLAGS, flags);
    }

    private static String mimeType(String name) {
        int dot = name.lastIndexOf('.');
        String m = dot < 0 ? null : MimeTypeMap.getSingleton().getMimeTypeFromExtension(name.substring(dot + 1).toLowerCase(java.util.Locale.ROOT));
        return m != null ? m : "application/octet-stream";
    }

    @Override
    public Cursor queryDocument(String documentId, String[] projection) throws FileNotFoundException {
        MatrixCursor c = new MatrixCursor(projection != null ? projection : DOC_COLUMNS);
        addRow(c, documentId, file(documentId));
        return c;
    }

    @Override
    public Cursor queryChildDocuments(String parentDocumentId, String[] projection, String sortOrder) throws FileNotFoundException {
        MatrixCursor c = new MatrixCursor(projection != null ? projection : DOC_COLUMNS);
        File[] files = file(parentDocumentId).listFiles();
        if (files != null) for (File f : files) addRow(c, child(parentDocumentId, f.getName()), f);
        return c;
    }

    @Override
    public ParcelFileDescriptor openDocument(String documentId, String mode, CancellationSignal signal) throws FileNotFoundException {
        File f = file(documentId);
        int m = ParcelFileDescriptor.parseMode(mode);
        ParcelFileDescriptor pfd = ParcelFileDescriptor.open(f, m);
        if ((m & ParcelFileDescriptor.MODE_WRITE_ONLY) != 0 || (m & ParcelFileDescriptor.MODE_READ_WRITE) != 0) f.setReadable(true, false);
        return pfd;
    }

    @Override
    public String createDocument(String parentDocumentId, String mimeType, String displayName) throws FileNotFoundException {
        File dir = file(parentDocumentId);
        String name = displayName.replace('/', '_');
        File f = new File(dir, name);
        for (int n = 1; f.exists(); n++) {
            int dot = name.lastIndexOf('.');
            f = new File(dir, dot > 0 ? name.substring(0, dot) + " (" + n + ")" + name.substring(dot) : name + " (" + n + ")");
        }
        try {
            boolean ok = Document.MIME_TYPE_DIR.equals(mimeType) ? f.mkdir() : f.createNewFile();
            if (!ok) throw new FileNotFoundException("cannot create " + name);
        } catch (IOException e) {
            throw new FileNotFoundException(e.getMessage());
        }
        // Guest apps run as other users of the guest: they need to reach what the host adds.
        f.setReadable(true, false);
        f.setWritable(true, false);
        if (f.isDirectory()) f.setExecutable(true, false);
        return child(parentDocumentId, f.getName());
    }

    @Override
    public void deleteDocument(String documentId) throws FileNotFoundException {
        if (!documentId.contains("/")) throw new FileNotFoundException(documentId);
        Files.delete(file(documentId));
    }

    @Override
    public String renameDocument(String documentId, String displayName) throws FileNotFoundException {
        if (!documentId.contains("/")) throw new FileNotFoundException(documentId);
        File f = file(documentId);
        File to = new File(f.getParentFile(), displayName.replace('/', '_'));
        if (to.exists() || !f.renameTo(to)) throw new FileNotFoundException("cannot rename " + documentId);
        String parent = documentId.substring(0, documentId.lastIndexOf('/'));
        return child(parent, to.getName());
    }

    @Override
    public boolean isChildDocument(String parentDocumentId, String documentId) {
        return documentId.startsWith(parentDocumentId + "/");
    }
}
