package stirling.software.jpdfium.doc;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertTrue;

import java.util.Arrays;
import java.util.List;

import org.junit.jupiter.api.Test;

import stirling.software.jpdfium.doc.PdfDiff.ChangeType;
import stirling.software.jpdfium.doc.PdfDiff.TextChange;

class PdfDiffBoundsTest {

    @Test
    void identicalInputsProduceNoChanges() {
        String[] lines = lines(3000, "line");
        assertTrue(PdfDiff.diffLines(lines, lines.clone(), 0).isEmpty());
    }

    @Test
    void commonPrefixAndSuffixAreTrimmedBeforeLcsAllocation() {
        int prefix = 5000;
        String[] a = new String[prefix * 2 + 1];
        String[] b = new String[prefix * 2 + 1];
        for (int i = 0; i < prefix; i++) {
            a[i] = "prefix-" + i;
            b[i] = "prefix-" + i;
            int tail = prefix + 1 + i;
            a[tail] = "suffix-" + i;
            b[tail] = "suffix-" + i;
        }
        a[prefix] = "old";
        b[prefix] = "new";

        List<TextChange> changes = PdfDiff.diffLines(a, b, 3);
        assertEquals(1, changes.size());
        TextChange change = changes.get(0);
        assertEquals(3, change.pageIndex());
        assertEquals(ChangeType.MODIFICATION, change.type());
        assertEquals("old", change.oldText());
        assertEquals("new", change.newText());
    }

    @Test
    void computeLcsTrimsSharedEnds() {
        String[] a = new String[2001];
        String[] b = new String[2001];
        for (int i = 0; i < a.length; i++) {
            a[i] = "line-" + i;
            b[i] = "line-" + i;
        }
        a[1000] = "old";
        b[1000] = "new";

        int[][] lcs = PdfDiff.computeLCS(a, b);
        assertEquals(2, lcs.length);
        assertEquals(2, lcs[0].length);
        assertEquals(0, lcs[1][1]);
    }

    @Test
    void largeDifferingMiddleFallsBackWithoutLcsAllocation() {
        int count = 2500;
        String[] a = lines(count, "old");
        String[] b = lines(count, "new");

        List<TextChange> changes = PdfDiff.diffLines(a, b, 7);
        assertNotNull(changes);
        assertEquals(count * 2, changes.size());
        assertEquals(ChangeType.DELETION, changes.get(0).type());
        assertEquals("old-0", changes.get(0).oldText());
        assertEquals(ChangeType.INSERTION, changes.get(1).type());
        assertEquals("new-0", changes.get(1).newText());
        assertEquals(7, changes.get(changes.size() - 1).pageIndex());
    }

    @Test
    void lcsBoundaryRowAndColumnCountTowardTheCellBudget() {
        int m = 1000;
        int n = 4000;
        String[] a = repeated(m, "old");
        String[] b = repeated(n, "new");

        List<TextChange> changes = PdfDiff.diffLines(a, b, 5);

        assertEquals(m + n, changes.size(),
                "m*n == budget must still reject the (m+1)*(n+1) table");
        assertEquals(ChangeType.DELETION, changes.get(0).type());
        assertEquals("old", changes.get(0).oldText());
        assertEquals(ChangeType.INSERTION, changes.get(1).type());
        assertEquals("new", changes.get(1).newText());
        assertEquals(5, changes.get(changes.size() - 1).pageIndex());
    }

    @Test
    void oneSidedDeletionsBypassLcsAllocation() {
        String[] a = {"same", "old-1", "old-2", "tail"};
        String[] b = {"same", "tail"};

        List<TextChange> changes = PdfDiff.diffLines(a, b, 2);

        assertEquals(2, changes.size());
        assertEquals(ChangeType.DELETION, changes.get(0).type());
        assertEquals("old-1", changes.get(0).oldText());
        assertEquals("", changes.get(0).newText());
        assertEquals(ChangeType.DELETION, changes.get(1).type());
        assertEquals("old-2", changes.get(1).oldText());
        assertEquals(2, changes.get(1).pageIndex());
    }

    @Test
    void oneSidedInsertionsBypassLcsAllocation() {
        String[] a = {"same", "tail"};
        String[] b = {"same", "new-1", "new-2", "tail"};

        List<TextChange> changes = PdfDiff.diffLines(a, b, 4);

        assertEquals(2, changes.size());
        assertEquals(ChangeType.INSERTION, changes.get(0).type());
        assertEquals("", changes.get(0).oldText());
        assertEquals("new-1", changes.get(0).newText());
        assertEquals(ChangeType.INSERTION, changes.get(1).type());
        assertEquals("new-2", changes.get(1).newText());
        assertEquals(4, changes.get(1).pageIndex());
    }

    private static String[] repeated(int count, String value) {
        String[] lines = new String[count];
        Arrays.fill(lines, value);
        return lines;
    }

    private static String[] lines(int count, String prefix) {
        String[] lines = new String[count];
        for (int i = 0; i < count; i++) {
            lines[i] = prefix + "-" + i;
        }
        return lines;
    }
}
