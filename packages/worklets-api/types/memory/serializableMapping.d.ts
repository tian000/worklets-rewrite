import type { SerializableRef } from './types';
export declare function setSerializableMapping(_value: object, _mapping: unknown): void;
export declare function getSerializableMapping(_value: object): SerializableRef | undefined;
export declare function hasSerializableMapping(_value: object): boolean;
export declare function removeSerializableMapping(_value: object): void;
