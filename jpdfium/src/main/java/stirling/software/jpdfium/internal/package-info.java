/**
 * Types that cross the public API but are not meant to be implemented.
 *
 * <p>{@link RenderedPageView} holds a rasterised page returned by
 * {@link JpdfiumLib#renderPageView(long, int)}, and {@link PixelFormat} names
 * the raw frame layout inside it. The package is exported only so callers and
 * codec implementations can consume those results.
 */
package stirling.software.jpdfium.internal;

import stirling.software.jpdfium.panama.JpdfiumLib;
