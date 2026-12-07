import type { Blob } from './Blob';
interface NetworkingEvent {
    type: string;
    target: EventTargetLite;
    currentTarget: EventTargetLite;
    loaded: number;
    total: number;
    lengthComputable: boolean;
    message?: string;
    data?: string | ArrayBuffer | Blob;
    origin?: string;
    lastEventId?: string;
    code?: number;
    reason?: string;
    wasClean?: boolean;
}
export type NetworkingEventListener = (event: NetworkingEvent) => void;
type EventListenerOptions = {
    once?: boolean;
    signal?: AbortSignalLite;
};
type AbortSignalLite = {
    aborted: boolean;
    addEventListener(type: string, listener: () => void): void;
    removeEventListener?(type: string, listener: () => void): void;
};
export declare class EventTargetLite {
    private eventListeners;
    private handlerRegistrations;
    private handlers;
    addEventListener(type: string, listener: NetworkingEventListener, options?: EventListenerOptions | boolean): void;
    removeEventListener(type: string, listener: NetworkingEventListener): void;
    private removeRegistration;
    /**
     * https://html.spec.whatwg.org/multipage/webappapis.html#event-handlers - an
     * `on<type>` handler joins the listener list at the moment it is first
     * assigned, so a listener registered before it still runs first. Subclasses
     * declare their handler names so the accessors can enforce that.
     */
    protected __getHandler(type: string): NetworkingEventListener | null;
    protected __setHandler(type: string, value: NetworkingEventListener | null): void;
    /**
     * Subclasses that keep their handlers as plain properties are dispatched the
     * old way: the handler runs first, then the registered listeners.
     */
    private __plainHandler;
    __dispatch(type: string, extra?: Partial<NetworkingEvent>): void;
    private invokeListener;
}
export {};
