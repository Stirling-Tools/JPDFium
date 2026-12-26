package stirling.software.jpdfium.doc;

import stirling.software.jpdfium.panama.FfmHelper;
import stirling.software.jpdfium.panama.StructureBindings;

import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.lang.invoke.MethodHandle;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Optional;
import stirling.software.jpdfium.exception.JPDFiumException;

/**
 * Navigate the tagged structure tree of a PDF page.
 *
 * <p>The structure tree provides accessibility information (tags) that describe
 * the logical reading order and document semantics (paragraphs, headings,
 * tables, etc.).
 *
 * <pre>{@code
 * try (var doc = PdfDocument.open(path);
 *      var page = doc.openPage(0)) {
 *     MemorySegment rawPage = JpdfiumLib.pageRawHandle(page.nativeHandle());
 *     List<StructElement> tree = PdfStructureTree.get(rawPage);
 *     for (StructElement e : tree) {
 *         System.out.printf("  %s: %s%n", e.type(),
 *             e.altText().orElse(""));
 *     }
 * }
 * }</pre>
 */
public final class PdfStructureTree {

    private static final int MAX_DEPTH = 100;
    private static final int SCRATCH_BYTES = 1024;

    private PdfStructureTree() {}

    /**
     * Get the structure tree for a page.
     *
     * @param page raw FPDF_PAGE segment
     * @return the top-level structure elements, empty list if no structure tree
     */
    public static List<StructElement> get(MemorySegment page) {
        MemorySegment tree;
        try {
            tree = (MemorySegment) StructureBindings.FPDF_StructTree_GetForPage.invokeExact(page);
        } catch (Throwable t) { throw new JPDFiumException("FPDF_StructTree_GetForPage failed", t); }

        if (tree.equals(MemorySegment.NULL)) {
            return Collections.emptyList();
        }

        try (Arena arena = Arena.ofConfined()) {
            try {
                MemorySegment scratch = arena.allocate(SCRATCH_BYTES);
                int count;
                try {
                    count = (int) StructureBindings.FPDF_StructTree_CountChildren.invokeExact(tree);
                } catch (Throwable t) { throw new JPDFiumException(t); }

                if (count <= 0) return Collections.emptyList();

                List<StructElement> result = new ArrayList<>(count);
                for (int i = 0; i < count; i++) {
                    MemorySegment child;
                    try {
                        child = (MemorySegment) StructureBindings.FPDF_StructTree_GetChildAtIndex.invokeExact(tree, i);
                    } catch (Throwable t) { throw new JPDFiumException(t); }

                    if (!child.equals(MemorySegment.NULL)) {
                        result.add(buildElement(child, 0, scratch));
                    }
                }
                return Collections.unmodifiableList(result);
            } finally {
                try {
                    StructureBindings.FPDF_StructTree_Close.invokeExact(tree);
                } catch (Throwable t) { /* close is best-effort */ }
            }
        }
    }

    private static StructElement buildElement(MemorySegment elem, int depth, MemorySegment scratch) {
        String type = getWideStringProp(elem, StructureBindings.FPDF_StructElement_GetType, scratch);
        Optional<String> title = optWideStringProp(elem, StructureBindings.FPDF_StructElement_GetTitle, scratch);
        Optional<String> altText = optWideStringProp(elem, StructureBindings.FPDF_StructElement_GetAltText, scratch);
        Optional<String> id = optWideStringProp(elem, StructureBindings.FPDF_StructElement_GetID, scratch);
        Optional<String> lang = optWideStringProp(elem, StructureBindings.FPDF_StructElement_GetLang, scratch);

        List<StructElement> children;
        if (depth >= MAX_DEPTH) {
            children = Collections.emptyList();
        } else {
            int count;
            try {
                count = (int) StructureBindings.FPDF_StructElement_CountChildren.invokeExact(elem);
            } catch (Throwable t) { throw new JPDFiumException(t); }

            if (count <= 0) {
                children = Collections.emptyList();
            } else {
                children = new ArrayList<>(count);
                for (int i = 0; i < count; i++) {
                    MemorySegment child;
                    try {
                        child = (MemorySegment) StructureBindings.FPDF_StructElement_GetChildAtIndex.invokeExact(elem, i);
                    } catch (Throwable t) { throw new JPDFiumException(t); }
                    if (!child.equals(MemorySegment.NULL)) {
                        children.add(buildElement(child, depth + 1, scratch));
                    }
                }
            }
        }

        return new StructElement(type, title, altText, id, lang, children);
    }

    private static String getWideStringProp(MemorySegment elem, MethodHandle getter, MemorySegment scratch) {
        long needed;
        try {
            needed = (long) getter.invokeExact(elem, MemorySegment.NULL, 0L);
        } catch (Throwable t) { throw new JPDFiumException(t); }
        if (needed <= 2) return "";

        if (needed <= scratch.byteSize()) {
            return readWideStringProp(elem, getter, scratch, needed);
        }
        try (Arena tmp = Arena.ofConfined()) {
            return readWideStringProp(elem, getter, tmp.allocate(needed), needed);
        }
    }

    private static String readWideStringProp(MemorySegment elem, MethodHandle getter,
                                              MemorySegment buf, long needed) {
        long written;
        try {
            written = (long) getter.invokeExact(elem, buf, needed);
        } catch (Throwable t) { throw new JPDFiumException(t); }
        if (written <= 0 || written > needed) {
            throw new JPDFiumException("structure property read failed");
        }
        return FfmHelper.fromWideString(buf, written);
    }

    private static Optional<String> optWideStringProp(MemorySegment elem, MethodHandle getter,
                                                       MemorySegment scratch) {
        String val = getWideStringProp(elem, getter, scratch);
        return val.isEmpty() ? Optional.empty() : Optional.of(val);
    }
}
