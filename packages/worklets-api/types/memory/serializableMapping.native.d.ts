import type { SerializableRef } from './types';
export declare function setSerializableMapping(value: object, mapping: unknown): void;
export declare function getSerializableMapping(value: object): SerializableRef | undefined;
export declare function hasSerializableMapping(value: object): boolean;
export declare function removeSerializableMapping(value: object): void;
