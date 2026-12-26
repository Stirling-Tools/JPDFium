package stirling.software.jpdfium;

import java.io.IOException;
import java.io.OutputStream;
import java.lang.foreign.MemorySegment;
import java.nio.file.FileSystems;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;

import stirling.software.jpdfium.doc.Bookmark;
import stirling.software.jpdfium.doc.PdfBookmarkEditor;
import stirling.software.jpdfium.doc.PdfMerger;
import stirling.software.jpdfium.doc.PdfPageImporter;
import stirling.software.jpdfium.exception.JPDFiumException;
import stirling.software.jpdfium.model.SaveOptions;
import stirling.software.jpdfium.model.StorageOptions;
import stirling.software.jpdfium.panama.OutputTransaction;
import stirling.software.jpdfium.panama.QpdfLib;

/**
 * Merge multiple PDF documents into one.
 *
 * <pre>{@code
 * // Merge from open documents
 * PdfDocument merged = PdfMerge.merge(List.of(doc1, doc2, doc3));
 * merged.save(Path.of("merged.pdf"));
 *
 * // Merge from file paths
 * PdfDocument merged = PdfMerge.mergeFiles(List.of(
 *     Path.of("a.pdf"), Path.of("b.pdf"), Path.of("c.pdf")));
 * merged.save(Path.of("merged.pdf"));
 * }</pre>
 */
public final class PdfMerge {

    private PdfMerge() {}

    /**
     * Merge multiple open PDF documents into a new document.
     *
     * <p>All pages from each source document are imported in order. The source
     * documents must remain open during this call but can be closed immediately
     * afterwards - the returned document is fully self-contained. The caller owns
     * the returned document and must close it.
     *
     * @param documents list of open source documents
     * @return merged document
     * @throws IllegalArgumentException if the list is empty
     */
    public static PdfDocument merge(List<PdfDocument> documents) {
        return merge(documents, StorageOptions.defaults());
    }

    /**
     * Merge multiple open PDF documents with explicit storage control.
     * FILE mode fails loudly when the native file-backed merge is unavailable
     * or fails; live documents are materialized to temp files first.
     *
     * <p>Bookmarks from every source are carried into the result with their
     * page targets remapped to the merged page order.
     */
    @SuppressWarnings("PMD.CloseResource")
    public static PdfDocument merge(List<PdfDocument> documents, StorageOptions options) {
        if (documents.isEmpty()) throw new IllegalArgumentException("At least one document is required");
        if (documents.size() == 1) return reopenViaBytes(documents.getFirst());

        int pageOffset = 0;
        for (PdfDocument sourceDoc : documents) {
            pageOffset += sourceDoc.pageCount();
        }

        if (options.mode() != StorageOptions.Mode.MEMORY) {
            if (QpdfLib.isMergeFilesSupported()) {
                List<Path> cleanup = new ArrayList<>();
                try {
                    // A document opened from a path may have been edited in
                    // memory since; never merge the file behind its back.
                    // Serialize each live document to a temp (native save, no
                    // Java heap) and merge those.
                    List<Path> filePaths = new ArrayList<>(documents.size());
                    for (PdfDocument sourceDoc : documents) {
                        Path materialized = options.createTempFile("jpdfium-merge-src", ".pdf");
                        cleanup.add(materialized);
                        sourceDoc.saveTo(materialized, SaveOptions.ephemeral());
                        filePaths.add(materialized);
                    }
                    Path tmp = options.createTempFile("jpdfium-merge", ".pdf");
                    cleanup.add(tmp);
                    if (QpdfLib.mergeFiles(filePaths, tmp, false)) {
                        try (PdfDocument verify = PdfDocument.open(tmp)) {
                            if (verify.pageCount() == pageOffset) {
                                cleanup.remove(tmp);
                                return PdfDocument.openTemp(tmp);
                            }
                        }
                    }
                } catch (IOException | RuntimeException _) {
                    // Fall through to the in-memory paths below
                } finally {
                    for (Path leftover : cleanup) {
                        deleteQuietly(leftover);
                    }
                }
            }
            if (options.mode() == StorageOptions.Mode.FILE) {
                throw new JPDFiumException("file-backed merge failed");
            }
        }

        if (PdfMerger.isSupported()) {
            byte[] mergedBytes = PdfMerger.mergeDocuments(documents.toArray(new PdfDocument[0]));
            if (mergedBytes != null) {
                PdfDocument candidate = null;
                try {
                    candidate = PdfDocument.open(mergedBytes);
                    if (candidate.pageCount() == pageOffset) {
                        return candidate;
                    }
                    candidate.close();
                } catch (Exception _) {
                    if (candidate != null) try { candidate.close(); } catch (Exception _) { /* best-effort close of rejected candidate */ }
                }
            }
        }

        PdfDocument destinationDoc = reopenViaBytes(documents.getFirst());
        MemorySegment rawDestination = destinationDoc.rawHandle();
        int insertIndex = destinationDoc.pageCount();
        for (int i = 1; i < documents.size(); i++) {
            PdfPageImporter.importPages(rawDestination, documents.get(i).rawHandleForRead(), null, insertIndex);
            insertIndex = destinationDoc.pageCount();
        }

        // FPDF_ImportPages leaves imported pages referencing objects owned by source documents;
        // serialize and reload while sources remain open so the returned document is standalone.
        return detachWithBookmarks(destinationDoc, collectMergedBookmarks(documents), options);
    }

    /**
     * Merge PDF files from paths into a new document.
     *
     * <p>Opens each file, imports all pages, closes the sources, and returns a
     * fully self-contained document. Bookmarks are carried into the result
     * with their page targets remapped to the merged page order. The caller
     * owns the returned document and must close it.
     *
     * @param paths file paths to merge
     * @return merged document
     * @throws IllegalArgumentException if the list is empty
     */
    public static PdfDocument mergeFiles(List<Path> paths) {
        return mergeFiles(paths, StorageOptions.defaults());
    }

    /**
     * Merge PDF files with explicit storage control.
     * FILE mode fails loudly when the native file-backed merge is unavailable
     * or fails.
     */
    public static PdfDocument mergeFiles(List<Path> paths, StorageOptions options) {
        return mergeFiles(paths, options, true);
    }

    /**
     * Shared file-merge implementation. {@code allowNativeFile = false} is used by
     * {@link #mergeFilesToFile} after the native file merge already failed, so the
     * fallback neither re-probes every input nor retries qpdf a second time.
     */
    @SuppressWarnings({"PMD.CloseResource", "PMD.UseTryWithResources"})
    private static PdfDocument mergeFiles(List<Path> paths, StorageOptions options,
                                          boolean allowNativeFile) {
        if (paths.isEmpty()) throw new IllegalArgumentException("At least one file path is required");
        if (paths.size() == 1) {
            try (PdfDocument singleDoc = PdfDocument.open(paths.getFirst())) {
                return reopenViaBytes(singleDoc);
            }
        }

        boolean probeFoundUnopenable = false;
        if (allowNativeFile && options.mode() != StorageOptions.Mode.MEMORY
                && QpdfLib.isMergeFilesSupported()) {
            try {
                int expectedPages = 0;
                boolean allOpenable = true;
                for (Path p : paths) {
                    try (PdfDocument doc = PdfDocument.open(p)) {
                        expectedPages += doc.pageCount();
                    } catch (Exception _) {
                        allOpenable = false;
                        // Native open only sees a pathname, so it cannot reach
                        // files on non-default filesystems (e.g. ZIP filesystems)
                        // even when Files.readAllBytes can. Only a failure on an
                        // existing default-filesystem regular file proves the
                        // bytes-based fallback would fail too.
                        if (p.getFileSystem().equals(FileSystems.getDefault())
                                && Files.isRegularFile(p)) {
                            probeFoundUnopenable = true;
                        }
                        break;
                    }
                }
                if (allOpenable && expectedPages > 0) {
                    Path tmp = options.createTempFile("jpdfium-merge", ".pdf");
                    boolean done = false;
                    try {
                        if (QpdfLib.mergeFiles(paths, tmp, false)) {
                            try (PdfDocument verify = PdfDocument.open(tmp)) {
                                if (verify.pageCount() == expectedPages) {
                                    // PdfDocument has no adoption helper for the already-open
                                    // verify handle, so reopen with openTemp(tmp) to make it own
                                    // and delete the temp file on close.
                                    PdfDocument owned = PdfDocument.openTemp(tmp);
                                    done = true;
                                    return owned;
                                }
                            }
                        }
                    } finally {
                        if (!done) deleteQuietly(tmp);
                    }
                }
            // A native failure surfaces as JPDFiumException and openTemp() can throw
            // runtime exceptions, so catch Exception: otherwise a file-backed
            // failure escapes instead of falling through to the in-memory paths.
        } catch (IOException | RuntimeException _) {
                // Fall through to the paths below
            }
        }
        if (options.mode() == StorageOptions.Mode.FILE) {
            throw new JPDFiumException("file-backed merge unavailable or failed");
        }

        // The qpdf probe already proved a default-filesystem input cannot be
        // opened by PDFium; the bytes-based qpdf fallback would read and reject
        // the same broken path again. Non-default-filesystem inputs stay eligible.
        if (!probeFoundUnopenable && PdfMerger.isSupported()) {
            try {
                List<byte[]> inputBytes = new ArrayList<>(paths.size());
                int expectedPages = 0;
                boolean allOpenable = true;
                for (Path p : paths) {
                    byte[] b = Files.readAllBytes(p);
                    inputBytes.add(b);
                    try (PdfDocument doc = PdfDocument.open(b)) {
                        expectedPages += doc.pageCount();
                    } catch (Exception _) {
                        allOpenable = false;
                        break;
                    }
                }
                if (allOpenable && expectedPages > 0) {
                    byte[] mergedBytes = PdfMerger.mergeBytes(inputBytes);
                    if (mergedBytes != null) {
                        PdfDocument candidate = null;
                        try {
                            candidate = PdfDocument.open(mergedBytes);
                            if (candidate.pageCount() == expectedPages) {
                                return candidate;
                            }
                            candidate.close();
                        } catch (Exception _) {
                            if (candidate != null) try { candidate.close(); } catch (Exception _) { /* best-effort close of rejected candidate */ }
                        }
                    }
                }
            } catch (IOException _) {
                // Fall back to legacy import path
            }
        }
        List<PdfDocument> openedDocs = new ArrayList<>(paths.size());
        PdfDocument destinationDoc = null;
        try {
            destinationDoc = PdfDocument.open(paths.getFirst());
            MemorySegment rawDestination = destinationDoc.rawHandle();

            List<Bookmark> mergedBookmarks = new ArrayList<>();
            int pageOffset = 0;
            List<Bookmark> firstBookmarks = destinationDoc.bookmarks();
            if (!firstBookmarks.isEmpty()) {
                mergedBookmarks.addAll(offsetBookmarks(firstBookmarks, 0));
            }
            pageOffset += destinationDoc.pageCount();

            int insertIndex = destinationDoc.pageCount();
            for (int i = 1; i < paths.size(); i++) {
                PdfDocument sourceDoc = PdfDocument.open(paths.get(i));
                openedDocs.add(sourceDoc);
                List<Bookmark> sourceBookmarks = sourceDoc.bookmarks();
                if (!sourceBookmarks.isEmpty()) {
                    mergedBookmarks.addAll(offsetBookmarks(sourceBookmarks, pageOffset));
                }
                pageOffset += sourceDoc.pageCount();

                PdfPageImporter.importPages(rawDestination, sourceDoc.rawHandleForRead(), null, insertIndex);
                insertIndex = destinationDoc.pageCount();
            }
            PdfDocument detached = detachWithBookmarks(destinationDoc, mergedBookmarks, options);
            destinationDoc = null;
            return detached;
        } finally {
            if (destinationDoc != null) {
                try { destinationDoc.close(); } catch (RuntimeException _) { /* best-effort close */ }
            }
            for (PdfDocument openedDoc : openedDocs) {
                try { openedDoc.close(); } catch (RuntimeException _) { /* best-effort close */ }
            }
        }
    }

    /**
     * Merge PDF files from paths straight into an output file.
     *
     * <p>Unlike {@link #mergeFiles(List)}, no document bytes ever live on the
     * Java heap: inputs are read from disk and the result is written to disk
     * by native code. Peak heap stays flat regardless of input size, which is
     * what makes multi-gigabyte merges feasible.
     *
     * <p>Bookmarks from every input are merged natively with their titles,
     * hierarchy and page destinations remapped to the output page order. An
     * outline item whose source destination is not a page (a URI or file
     * action) keeps its title and position but loses the action.
     *
     * <p>Falls back to {@link #mergeFiles(List)} plus save when the
     * file-backed native path is unavailable.
     *
     * @param paths  file paths to merge in order
     * @param output destination PDF file path
     * @throws IOException on I/O error or merge failure
     */
    public static void mergeFilesToFile(List<Path> paths, Path output) throws IOException {
        mergeFilesToFile(paths, output, StorageOptions.defaults());
    }

    /**
     * Merge files straight to an output file with explicit storage control.
     * Existing output is replaced only after the merge succeeds. FILE mode
     * fails loudly when the native file-backed merge is unavailable or fails.
     */
    public static void mergeFilesToFile(List<Path> paths, Path output, StorageOptions options) throws IOException {
        if (paths.isEmpty()) throw new IllegalArgumentException("At least one file path is required");
        if (output == null) throw new IllegalArgumentException("output must not be null");
        if (paths.size() == 1) {
            // Use staging so the destination is replaced only on success and aliased
            // inputs (src == output) are handled safely, matching the multi-input path.
            try (OutputTransaction tx = OutputTransaction.begin(output, options.durable())) {
                try (OutputStream out = Files.newOutputStream(tx.staging(), StandardOpenOption.TRUNCATE_EXISTING)) {
                    Files.copy(paths.getFirst(), out);
                }
                tx.publish(SaveOptions.ephemeral());
            }
            return;
        }

        if (options.mode() != StorageOptions.Mode.MEMORY && QpdfLib.isMergeFilesSupported()
                && stageNativeMerge(paths, output, options)) {
            return;
        }
        if (options.mode() == StorageOptions.Mode.FILE) {
            throw new JPDFiumException("file-backed merge unavailable or failed");
        }

        // Save through a staging file so the destination is replaced only after the
        // merge and the save both succeed; a failed save must not truncate it.
        try (OutputTransaction tx = OutputTransaction.begin(output, options.durable())) {
            try (PdfDocument merged = mergeFiles(paths, options, false)) {
                merged.saveTo(tx.staging(), SaveOptions.ephemeral());
            }
            tx.publish(SaveOptions.ephemeral());
        }
    }

    /**
     * Native-merge into a staging file and replace {@code output} only on
     * success: qpdf must never truncate an input it is still reading when the
     * output aliases one of the inputs. Returns false when the native path is
     * unavailable or fails; the caller then falls back or fails in FILE mode.
     */
    private static boolean stageNativeMerge(List<Path> paths, Path output, StorageOptions options)
            throws IOException {
        OutputTransaction tx;
        try {
            tx = OutputTransaction.begin(output, options.durable());
        } catch (IOException _) {
            return false;
        }
        try (tx) {
            if (!QpdfLib.mergeFiles(paths, tx.staging(), false) || Files.size(tx.staging()) == 0) {
                return false;
            }
            tx.publish(SaveOptions.ephemeral());
            return true;
        }
    }

    /**
     * Serialize an import-merged document with its outline and reopen it standalone,
     * closing {@code merged}. Outside MEMORY mode the result never becomes a byte[].
     */
    static PdfDocument detachWithBookmarks(PdfDocument merged, List<Bookmark> bookmarks, StorageOptions options) {
        try (merged) {
            if (options.mode() == StorageOptions.Mode.MEMORY) {
                return PdfDocument.open(bookmarks.isEmpty()
                        ? merged.saveBytes()
                        : PdfBookmarkEditor.setBookmarks(merged, bookmarks));
            }
            Path tmp = options.createTempFile("jpdfium-merge-bm", ".pdf");
            boolean done = false;
            try {
                PdfBookmarkEditor.setBookmarks(merged, bookmarks, tmp, false);
                PdfDocument owned = PdfDocument.openTemp(tmp);
                done = true;
                return owned;
            } finally {
                if (!done) deleteQuietly(tmp);
            }
        } catch (IOException e) {
            throw new JPDFiumException("Failed to write the merged document", e);
        }
    }

    /** Best-effort temp cleanup: a failed delete must not mask the real outcome. */
    private static void deleteQuietly(Path path) {
        if (path != null) {
            try {
                Files.deleteIfExists(path);
            } catch (IOException _) {
                // best-effort temp cleanup
            }
        }
    }

    @SuppressWarnings("PMD.CloseResource")
    private static List<Bookmark> collectMergedBookmarks(List<PdfDocument> documents) {
        List<Bookmark> merged = new ArrayList<>();
        int pageOffset = 0;
        for (PdfDocument document : documents) {
            List<Bookmark> sourceBookmarks = document.bookmarks();
            if (!sourceBookmarks.isEmpty()) {
                merged.addAll(offsetBookmarks(sourceBookmarks, pageOffset));
            }
            pageOffset += document.pageCount();
        }
        return merged;
    }

    private static List<Bookmark> offsetBookmarks(List<Bookmark> bookmarks, int pageOffset) {
        List<Bookmark> result = new ArrayList<>(bookmarks.size());
        for (Bookmark bookmark : bookmarks) {
            int newPageIndex = bookmark.pageIndex() >= 0 ? bookmark.pageIndex() + pageOffset : -1;
            List<Bookmark> newChildren = bookmark.hasChildren()
                    ? offsetBookmarks(bookmark.children(), pageOffset)
                    : Collections.emptyList();
            result.add(new Bookmark(
                    bookmark.title(),
                    newPageIndex,
                    newChildren,
                    bookmark.actionType(),
                    bookmark.uri(),
                    bookmark.filePath()));
        }
        return result;
    }

    private static PdfDocument reopenViaBytes(PdfDocument source) {
        return PdfDocument.open(source.saveBytes());
    }
}
